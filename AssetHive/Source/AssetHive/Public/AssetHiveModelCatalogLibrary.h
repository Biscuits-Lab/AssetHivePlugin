#pragma once
#include "CoreMinimal.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "AssetHiveModelCatalogLibrary.generated.h"

UCLASS()
class ASSETHIVE_API UAssetHiveModelCatalogLibrary : public UBlueprintFunctionLibrary
{
    GENERATED_BODY()
public:
	// 批量查询已登记身份和已知路径，不加载资源；供只读状态协议使用。
	UFUNCTION(BlueprintCallable, Category="AssetHive")
	static FString QueryCharacterStatusAssets(const TArray<FString>& Keys, const TArray<FString>& Paths);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static int32 GetCharacterLodQualityVersion() { return 1; }

    // Observes the actual mesh. Never runs reduction, binding or reimport.
    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static FString InspectCharacterSk(class USkeletalMesh* Model);

    // 保留现有网格和布料源点标记，只接收相同拓扑、同骨架的 LOD0 权重。
    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static FString ReimportCharacterSkinWeights(class USkeletalMesh* Model, const FString& SourcePath);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static FString ProcessCharacterCloth(class USkeletalMesh* Model, const FString& RequestJson);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static FString CompleteSkinnedLodsFromStatic(class USkeletalMesh* Model, const FString& SourcePath, const FString& SourceHash, int32 SourceLod, bool bRegenerate, const FString& SourceMaterialsJson = TEXT(""));

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static bool VerifyGroomSource(UObject* Model, const FString& SourcePath);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static UObject* CopyGroomImportOptions(UObject* Model);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static FString GetLinkSkeletonBones(UObject* Skeleton);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static bool ReimportLinkedModel(UObject* Model, const FString& SourcePath, UObject* ImportOptions);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static UObject* ParseLinkMeshSource(UObject* ReferenceModel, const FString& SourcePath);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static void ReleaseLinkMeshSource(UObject* Model);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static FString GetStaticMaterialGeometry(class UStaticMesh* Model);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static void ProtectImportedLod(UObject* Model, int32 Index);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static FString CompleteConfiguredLods(UObject* Model, const TArray<int32>& ManualLevels, bool bRegenerate);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static FString CompleteCharacterLods(UObject* Model, const TArray<int32>& ManualLevels, bool bRegenerate, bool bSourceChanged = true);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static bool AssignExistingSkeleton(class USkeletalMesh* Model, class USkeleton* Skeleton, bool bAllowCompatibleExtensions = false);

    // Applies only the parent changes explicitly confirmed for this send.
    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static bool MergeConfirmedSkeletonHierarchy(class USkeletalMesh* Model, class USkeleton* Skeleton, const FString& ChangesJson);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static class USkeleton* CreateSkeletonForMesh(class USkeletalMesh* Model, const FString& PackagePath);

    UFUNCTION(BlueprintCallable, Category="AssetHive")
    static bool UpdateModelLevel(UObject* Model, const FString& SourceIdentity, const FString& SuitId = TEXT(""), const FString& SuitName = TEXT(""), FName SuitPart = NAME_None, bool bRefreshSharedCatalog = false);
};
