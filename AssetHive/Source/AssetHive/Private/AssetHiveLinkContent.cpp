#include "AssetHiveModelCatalogLibrary.h"
#include "GroomAsset.h"
#include "GroomAssetImportData.h"
#include "GroomImportOptions.h"
#include "HairDescription.h"
#include "HairStrandsEditor.h"
#include "HairStrandsTranslator.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/NameAsStringProxyArchive.h"
#include "Animation/Skeleton.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonSerializer.h"
#include "AssetImportTask.h"
#include "EditorReimportHandler.h"
#include "Engine/StaticMesh.h"
#include "Engine/SkeletalMesh.h"
#include "Factories/ReimportFbxStaticMeshFactory.h"
#include "Factories/ReimportFbxSkeletalMeshFactory.h"
#include "Misc/Paths.h"
#include "UObject/StrongObjectPtr.h"
#include "Factories/FbxFactory.h"
#include "Factories/FbxImportUI.h"
#include "Factories/FbxStaticMeshImportData.h"
#include "Factories/FbxSkeletalMeshImportData.h"
#include "Factories/FbxTextureImportData.h"
#include "AssetCompilingManager.h"
#include "UObject/Package.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "StaticMeshAttributes.h"
#include "Misc/SecureHash.h"
#include "Misc/ScopedCVar.h"

// Per-slot geometry evidence is independent of FBX slot names and vertex order.
// Missing evidence never authorizes borrowing another mesh's material.
FString UAssetHiveModelCatalogLibrary::GetStaticMaterialGeometry(UStaticMesh* Model)
{
    FMeshDescription* Mesh = Model ? Model->GetMeshDescription(0) : nullptr;
    if (!Mesh) return TEXT("{}");
    FStaticMeshAttributes Attributes(*Mesh);
    const auto Positions = Attributes.GetVertexPositions();
    const auto Names = Attributes.GetPolygonGroupMaterialSlotNames();
    TMap<FString, TArray<FString>> Groups;
    for (const FTriangleID Triangle : Mesh->Triangles().GetElementIDs())
    {
        TArray<FString> Corners;
        for (const FVertexInstanceID Corner : Mesh->GetTriangleVertexInstances(Triangle))
        {
            const FVector3f P = Positions[Mesh->GetVertexInstanceVertex(Corner)];
            Corners.Add(FString::Printf(TEXT("%lld,%lld,%lld"),
                FMath::RoundToInt64(double(P.X) * 1000.0),
                FMath::RoundToInt64(double(P.Y) * 1000.0),
                FMath::RoundToInt64(double(P.Z) * 1000.0)));
        }
        Corners.Sort();
        Groups.FindOrAdd(Names[Mesh->GetTrianglePolygonGroup(Triangle)].ToString()).Add(FString::Join(Corners, TEXT(";")));
    }
    TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();
    for (auto& Group : Groups)
    {
        Group.Value.Sort();
        Result->SetStringField(Group.Key, FMD5::HashAnsiString(*FString::Join(Group.Value, TEXT("|"))));
    }
    FString Json;
    FJsonSerializer::Serialize(Result, TJsonWriterFactory<>::Create(&Json));
    return Json;
}

// The FBX coordinate system, triangulation and build settings must be applied
// before comparing with UE data. Parse into transient objects ONLY, without
// AssetTools, saving packages, creating materials, or touching shared skeletons.
UObject* UAssetHiveModelCatalogLibrary::ParseLinkMeshSource(UObject* ReferenceModel, const FString& SourcePath)
{
    UStaticMesh* Static = Cast<UStaticMesh>(ReferenceModel);
    USkeletalMesh* Skeletal = Cast<USkeletalMesh>(ReferenceModel);
    if ((!Static && !Skeletal) || !FPaths::FileExists(SourcePath)) return nullptr;
    TStrongObjectPtr<UFbxFactory> Factory(NewObject<UFbxFactory>());
    auto* Task = NewObject<UAssetImportTask>(Factory.Get());
    auto* Options = NewObject<UFbxImportUI>(Factory.Get());
    Task->bAutomated = true;
    Task->Filename = SourcePath;
    Task->Options = Options;
    Factory->AssetImportTask = Task;
    Factory->SetDetectImportTypeOnImport(false);
    Options->bAutomatedImportShouldDetectType = false;
    Options->bImportAsSkeletal = Skeletal != nullptr;
    Options->MeshTypeToImport = Skeletal ? FBXIT_SkeletalMesh : FBXIT_StaticMesh;
    Options->bImportMesh = true;
    Options->bImportMaterials = false;
    Options->bImportTextures = false;
    Options->bImportAnimations = false;
    Options->bCreatePhysicsAsset = false;
    if (Static)
    {
        if (auto* Data = Cast<UFbxStaticMeshImportData>(Static->GetAssetImportData()))
            Options->StaticMeshImportData = DuplicateObject<UFbxStaticMeshImportData>(Data, Options);
        Options->StaticMeshImportData->bCombineMeshes = true;
        Options->StaticMeshImportData->bImportMeshLODs = true;
        Options->StaticMeshImportData->bAutoGenerateCollision = false;
    }
    else
    {
        if (auto* Data = Cast<UFbxSkeletalMeshImportData>(Skeletal->GetAssetImportData()))
            Options->SkeletalMeshImportData = DuplicateObject<UFbxSkeletalMeshImportData>(Data, Options);
        Options->SkeletalMeshImportData->bImportMorphTargets = true;
        // 临时网格仅解析原始槽位，禁止对 /Temp 虚拟包触发磁盘材质扫描。
        Options->TextureImportData->MaterialSearchLocation = EMaterialSearchLocation::DoNotSearch;
        Options->SkeletalMeshImportData->bUpdateSkeletonReferencePose = false;
        Options->SkeletalMeshImportData->bUseT0AsRefPose = false;
        // A private copy prevents the importer adding bones to the real rig.
        if (Skeletal->GetSkeleton())
            Options->Skeleton = DuplicateObject<USkeleton>(Skeletal->GetSkeleton(), GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), USkeleton::StaticClass()));
    }
    bool bCancelled = false;
    // FBX's static importer creates a sibling package rather than using its
    // supplied outer. Confine those in-memory packages to a unique /Temp root.
    const FString TempRoot = TEXT("/Temp/AssetHiveLink_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
    UPackage* Outer = CreatePackage(*(TempRoot + TEXT("/Source")));
    Outer->SetFlags(RF_Transient);
    UE_LOG(LogTemp, Display, TEXT("AssetHive link parse begin: %s"), *SourcePath);
    UObject* Result = UFactory::StaticImportObject(ReferenceModel->GetClass(), Outer,
        TEXT("AssetHiveLinkSource"),
        RF_Public | RF_Standalone, bCancelled, *SourcePath, nullptr, Factory.Get(), nullptr, GWarn);
    UE_LOG(LogTemp, Display, TEXT("AssetHive link parse complete"));
    Factory->CleanUp();
    if (bCancelled || !Result || !Result->GetOutermost()->GetName().StartsWith(TempRoot + TEXT("/"))) return nullptr;
    UObject* ParsedObjects[] = { Result };
    FAssetCompilingManager::Get().FinishCompilationForObjects(ParsedObjects);
    UE_LOG(LogTemp, Display, TEXT("AssetHive link parse compilation complete"));
    Result->SetFlags(RF_Transient);
    Result->ClearFlags(RF_Public | RF_Standalone);
    Result->GetOutermost()->SetFlags(RF_Transient);
    Result->GetOutermost()->SetDirtyFlag(false);
    Outer->SetDirtyFlag(false);
    return Result;
}

void UAssetHiveModelCatalogLibrary::ReleaseLinkMeshSource(UObject* Model)
{
    if (!Model || !Model->GetOutermost()->GetName().StartsWith(TEXT("/Temp/AssetHiveLink_"))) return;
    UObject* ParsedObjects[] = { Model };
    FAssetCompilingManager::Get().FinishCompilationForObjects(ParsedObjects);
    FAssetRegistryModule::AssetDeleted(Model);
    Model->ClearFlags(RF_Public | RF_Standalone);
    Model->SetFlags(RF_Transient);
    Model->GetOutermost()->SetFlags(RF_Transient);
    Model->GetOutermost()->SetDirtyFlag(false);
    Model->MarkAsGarbage();
}

bool UAssetHiveModelCatalogLibrary::ReimportLinkedModel(UObject* Model, const FString& SourcePath, UObject* ImportOptions)
{
    UFbxImportUI* Options = Cast<UFbxImportUI>(ImportOptions);
    if (!Model || !FPaths::FileExists(SourcePath) || !Options) return false;
    UFactory* Factory = nullptr;
    FReimportHandler* Handler = nullptr;
    if (Cast<UStaticMesh>(Model))
    {
        auto* Typed = NewObject<UReimportFbxStaticMeshFactory>();
        Factory = Typed;
        Handler = Typed;
    }
    else if (Cast<USkeletalMesh>(Model))
    {
        auto* Typed = NewObject<UReimportFbxSkeletalMeshFactory>();
        Factory = Typed;
        Handler = Typed;
    }
    if (!Factory) return false;
    TStrongObjectPtr<UFactory> KeepAlive(Factory);
    UAssetImportTask* Task = NewObject<UAssetImportTask>(Factory);
    Task->bAutomated = true;
    Task->Filename = SourcePath;
    Task->Options = ImportOptions;
    Factory->AssetImportTask = Task;
    // Interchange may replace this specified factory and report success with
    // no imported object when the new FBX has different node identifiers.
    // Use the explicit FBX factory throughout this operation; restore the
    // editor's preference when the scope ends.
    FScopedCVar<int32> LegacyFbx(TEXT("Interchange.FeatureFlags.Import.FBX"), 0);
    TArray<FString> Sources;
    if (!Handler->CanReimport(Model, Sources)) return false;
    // Convert old Interchange data using this job's explicit settings, never
    // editor defaults (which may import only one node or create collision).
    if (UStaticMesh* Mesh = Cast<UStaticMesh>(Model))
    {
        if (!Cast<UFbxStaticMeshImportData>(Mesh->GetAssetImportData()))
        {
            auto* Data = DuplicateObject<UFbxStaticMeshImportData>(Options->StaticMeshImportData, Mesh);
            if (Mesh->GetAssetImportData()) Data->SourceData = Mesh->GetAssetImportData()->SourceData;
            Mesh->SetAssetImportData(Data);
        }
    }
    else if (USkeletalMesh* SkinnedMesh = Cast<USkeletalMesh>(Model))
    {
        if (!Cast<UFbxSkeletalMeshImportData>(SkinnedMesh->GetAssetImportData()))
        {
            auto* Data = DuplicateObject<UFbxSkeletalMeshImportData>(Options->SkeletalMeshImportData, SkinnedMesh);
            if (SkinnedMesh->GetAssetImportData()) Data->SourceData = SkinnedMesh->GetAssetImportData()->SourceData;
            SkinnedMesh->SetAssetImportData(Data);
        }
    }
    FReimportManager::Instance()->OnPreReimport().Broadcast(Model);
    Handler->SetReimportPaths(Model, { SourcePath });
    const EReimportResult::Type Result = Handler->Reimport(Model);
    FReimportManager::Instance()->OnPostReimport().Broadcast(Model, Result == EReimportResult::Succeeded);
    if (Result != EReimportResult::Succeeded) return false;
    FAssetCompilingManager::Get().FinishCompilationForObjects({Model});
    const UAssetImportData* Data = Cast<UStaticMesh>(Model)
        ? Cast<UStaticMesh>(Model)->GetAssetImportData() : Cast<USkeletalMesh>(Model)->GetAssetImportData();
    // A successful handler must have consumed the requested file, not just
    // changed a filename or returned a generic task-success flag.
    return Data && Data->SourceData.SourceFiles.Num() > 0
        && Data->SourceData.SourceFiles[0].FileHash == FMD5Hash::HashFile(*SourcePath);
}

FString UAssetHiveModelCatalogLibrary::GetLinkSkeletonBones(UObject* Object)
{
    const USkeleton* Skeleton = Cast<USkeleton>(Object);
    TArray<TSharedPtr<FJsonValue>> Bones;
    if (Skeleton)
    {
        const FReferenceSkeleton& Ref = Skeleton->GetReferenceSkeleton();
        for (int32 Index = 0; Index < Ref.GetNum(); ++Index)
        {
            auto Bone = MakeShared<FJsonObject>();
            Bone->SetStringField(TEXT("name"), Ref.GetBoneName(Index).ToString());
            const int32 Parent = Ref.GetParentIndex(Index);
            Bone->SetStringField(TEXT("parent"), Parent == INDEX_NONE ? FString() : Ref.GetBoneName(Parent).ToString());
            Bones.Add(MakeShared<FJsonValueObject>(Bone));
        }
    }
    FString Result;
    FJsonSerializer::Serialize(Bones, TJsonWriterFactory<>::Create(&Result));
    return Result;
}

// Translate into memory only. No import task, package creation or asset save.
UObject* UAssetHiveModelCatalogLibrary::CopyGroomImportOptions(UObject* Model)
{
    const UGroomAsset* Groom = Cast<UGroomAsset>(Model);
    const UGroomAssetImportData* Data = Groom ? Cast<UGroomAssetImportData>(Groom->AssetImportData) : nullptr;
    return Data && Data->ImportOptions ? DuplicateObject<UGroomImportOptions>(Data->ImportOptions, GetTransientPackage()) : nullptr;
}

bool UAssetHiveModelCatalogLibrary::VerifyGroomSource(UObject* Model, const FString& SourcePath)
{
    UGroomAsset* Groom = Cast<UGroomAsset>(Model);
    if (!Groom) return false;
    const UGroomAssetImportData* ImportData = Cast<UGroomAssetImportData>(Groom->AssetImportData);
    if (!ImportData || !ImportData->ImportOptions) return false;
    FModuleManager::Get().LoadModule(TEXT("AlembicHairTranslatorModule"));
    FHairDescription Source;
    bool bTranslated = false;
    for (const auto& Translator : FGroomEditor::Get().GetHairTranslators())
    {
        if (Translator->CanTranslate(SourcePath))
        {
            bTranslated = Translator->Translate(SourcePath, Source, ImportData->ImportOptions->ConversionSettings);
            break;
        }
    }
    if (!bTranslated || !Source.IsValid()) return false;
    FHairDescription Existing = Groom->GetHairDescription();
    if (!Existing.IsValid()) return false;
    auto Serialize = [](FHairDescription& Description)
    {
        TArray<uint8> Bytes;
        FMemoryWriter Writer(Bytes, true);
        FNameAsStringProxyArchive Archive(Writer);
        Description.Serialize(Archive);
        return Bytes;
    };
    return Serialize(Source) == Serialize(Existing);
}
