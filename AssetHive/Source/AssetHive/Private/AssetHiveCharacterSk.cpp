#include "AssetHiveModelCatalogLibrary.h"
#include "AssetCompilingManager.h"
#include "ClothingAssetBase.h"
#include "EditorFramework/AssetImportData.h"
#include "Engine/SkeletalMesh.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/UnrealType.h"

namespace AssetHiveSk
{
// Inventory also accepts legacy clothing objects that do not wrap a Chaos CA.
static UObject* Reference(const UObject* Object, const FName Name)
{
    const auto* Property = Object ? FindFProperty<FObjectPropertyBase>(Object->GetClass(), Name) : nullptr;
    return Property ? Property->GetObjectPropertyValue_InContainer(Object) : nullptr;
}

static FString SourceDigest(const UAssetImportData* Data)
{
    if (!Data || Data->GetSourceData().SourceFiles.Num() != 1) return {};
    const auto& Hash = Data->GetSourceData().SourceFiles[0].FileHash;
    return Hash.IsValid() ? LexToString(Hash) : FString();
}

static bool HasSimulation(const UClothingAssetBase* Binding, int32 Index)
{
    TArray<FVector3f> Positions;
    TArray<uint32> Indices;
    TArray<float> Distances;
    Binding->GetSimulationMesh(Index, Positions, Indices, Distances);
    return !Positions.IsEmpty() && Indices.Num() >= 3;
}
}

FString UAssetHiveModelCatalogLibrary::InspectCharacterSk(USkeletalMesh* Model)
{
    if (!Model) return TEXT("{\"error\":\"No skeletal mesh\"}");
    FAssetCompilingManager::Get().FinishCompilationForObjects({ Model });
    const auto* Render = Model->GetResourceForRendering();
    const auto* Imported = Model->GetImportedModel();
    if (!Render || !Imported || Imported->LODModels.IsEmpty()
        || Render->LODRenderData.Num() != Imported->LODModels.Num())
        return TEXT("{\"error\":\"Incomplete SK LOD data\"}");

    auto Report = MakeShared<FJsonObject>();
    Report->SetStringField(TEXT("path"), Model->GetPathName());
    Report->SetStringField(TEXT("sourceMd5"), AssetHiveSk::SourceDigest(Model->GetAssetImportData()));
    Report->SetBoolField(TEXT("sameLod"), Model->GetClothLODBiasMode() == EClothLODBiasMode::MappingsToSameLOD);
    TArray<TSharedPtr<FJsonValue>> Bindings, Levels;
    for (const UClothingAssetBase* Binding : Model->GetMeshClothingAssets())
    {
        if (!Binding) return TEXT("{\"error\":\"Missing cloth binding object\"}");
        auto Row = MakeShared<FJsonObject>();
        Row->SetStringField(TEXT("guid"), Binding->GetAssetGuid().ToString());
        Row->SetStringField(TEXT("binding"), Binding->GetPathName());
        const auto* Asset = AssetHiveSk::Reference(Binding, TEXT("Asset"));
        const auto* Physics = AssetHiveSk::Reference(Asset ? Asset : Binding, TEXT("PhysicsAsset"));
        Row->SetStringField(TEXT("ca"), Asset ? Asset->GetPathName() : FString());
        Row->SetStringField(TEXT("phys"), Physics ? Physics->GetPathName() : FString());
        Row->SetStringField(TEXT("sourceMd5"), AssetHiveSk::SourceDigest(
            Cast<UAssetImportData>(AssetHiveSk::Reference(Asset, TEXT("AssetImportData")))));
        if (Asset && Binding->GetClass()->GetFName() == TEXT("ChaosClothAssetSKMClothingAsset"))
        {
            Row->SetBoolField(TEXT("sim0"), AssetHiveSk::HasSimulation(Binding, 0));
            Row->SetBoolField(TEXT("sim1"), AssetHiveSk::HasSimulation(Binding, 1));
        }
        Bindings.Add(MakeShared<FJsonValueObject>(Row));
    }
    for (int32 Level = 0; Level < Imported->LODModels.Num(); ++Level)
    {
        auto Row = MakeShared<FJsonObject>();
        Row->SetNumberField(TEXT("index"), Level);
        Row->SetNumberField(TEXT("triangles"), Render->LODRenderData[Level].GetTotalFaces());
        const auto& Sections = Imported->LODModels[Level].Sections;
        const auto* Info = Model->GetLODInfo(Level);
        TArray<TSharedPtr<FJsonValue>> Items;
        for (int32 Index = 0; Index < Sections.Num(); ++Index)
        {
            const auto& Section = Sections[Index];
            auto Item = MakeShared<FJsonObject>();
            int32 Material = Section.MaterialIndex;
            if (Info && Info->LODMaterialMap.IsValidIndex(Index) && Info->LODMaterialMap[Index] != INDEX_NONE)
                Material = Info->LODMaterialMap[Index];
            Item->SetNumberField(TEXT("index"), Index);
            Item->SetNumberField(TEXT("materialIndex"), Material);
            if (Model->GetMaterials().IsValidIndex(Material))
            {
                const auto& Slot = Model->GetMaterials()[Material];
                Item->SetStringField(TEXT("slot"), (Slot.ImportedMaterialSlotName.IsNone()
                    ? Slot.MaterialSlotName : Slot.ImportedMaterialSlotName).ToString());
            }
            Item->SetNumberField(TEXT("vertices"), Section.NumVertices);
            Item->SetNumberField(TEXT("mappingCount"), Section.ClothMappingDataLODs.IsEmpty() ? 0 : Section.ClothMappingDataLODs[0].Num());
            int32 AllMappings = 0;
            for (const auto& Mapping : Section.ClothMappingDataLODs) AllMappings += Mapping.Num();
            Item->SetNumberField(TEXT("totalMappings"), AllMappings);
            if (Section.ClothingData.AssetGuid.IsValid())
            {
                Item->SetStringField(TEXT("guid"), Section.ClothingData.AssetGuid.ToString());
                Item->SetNumberField(TEXT("clothLod"), Section.ClothingData.AssetLodIndex);
            }
            Items.Add(MakeShared<FJsonValueObject>(Item));
        }
        Row->SetArrayField(TEXT("sections"), Items);
        Levels.Add(MakeShared<FJsonValueObject>(Row));
    }
    Report->SetArrayField(TEXT("bindings"), Bindings);
    Report->SetArrayField(TEXT("levels"), Levels);
    FString Output;
    FJsonSerializer::Serialize(Report, TJsonWriterFactory<>::Create(&Output));
    return Output;
}
