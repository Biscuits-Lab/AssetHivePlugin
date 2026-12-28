#include "AssetHiveModelCatalogLibrary.h"
#include "AssetCompilingManager.h"
#include "ClothingAssetBase.h"
#include "EditorFramework/AssetImportData.h"
#include "Engine/SkeletalMesh.h"
#include "Hash/xxhash.h"
#include "Misc/ScopeExit.h"
#include "Misc/SecureHash.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Serialization/JsonSerializer.h"
#include "SkeletalMeshAttributes.h"
#include "UObject/StrongObjectPtr.h"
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

// 分区计数相同也可能绑错顶点。按位置、UV 和映射共同核对，允许减面重建重排顶点。
static bool CaptureMappings(const USkeletalMesh* Model, TArray<TArray<uint64>>& Out)
{
    const auto* Imported = Model->GetImportedModel();
    if (!Imported) return false;
    for (const FSkeletalMeshLODModel& Lod : Imported->LODModels)
    {
        for (const FSkelMeshSection& Section : Lod.Sections)
        {
            for (const auto& Map : Section.ClothMappingDataLODs)
            {
                if (Map.IsEmpty()) continue;
                const int32 Count = Section.SoftVertices.Num();
                if (Count == 0 || Map.Num() % Count != 0) return false;
                const int32 PerVertex = Map.Num() / Count;
                auto& Values = Out.AddDefaulted_GetRef();
                Values.Reserve(Count);
                for (int32 I = 0; I < Count; ++I)
                {
                    const auto& Vertex = Section.SoftVertices[I];
                    FXxHash64Builder Key;
                    Key.Update(&Vertex.Position, sizeof(Vertex.Position));
                    Key.Update(Vertex.UVs, sizeof(Vertex.UVs));
                    for (int32 J = 0; J < PerVertex; ++J)
                    {
                        const FMeshToMeshVertData& Record = Map[I * PerVertex + J];
                        Key.Update(&Record, STRUCT_OFFSET(FMeshToMeshVertData, Padding));
                    }
                    Values.Add(Key.Finalize().Hash);
                }
                Values.Sort();
            }
        }
    }
    return !Out.IsEmpty();
}
}

FString UAssetHiveModelCatalogLibrary::ReimportCharacterSkinWeights(USkeletalMesh* Model, const FString& SourcePath)
{
    if (!Model || !Model->GetAssetImportData() || Model->GetMeshClothingAssets().IsEmpty())
        return TEXT("目标模型缺少布料或导入记录。");
    // 只在临时包中导入源 FBX。全量重导会抹掉项目在原 SK 上记录的 ClothSourceBlocks。
    const FMD5Hash Hash = FMD5Hash::HashFile(*SourcePath);
    if (!Hash.IsValid()) return TEXT("无法读取蒙皮 FBX。");
    TStrongObjectPtr<USkeletalMesh> Source(Cast<USkeletalMesh>(ParseLinkMeshSource(Model, SourcePath)));
    if (!Source.IsValid()) return TEXT("无法解析蒙皮 FBX。");
    ON_SCOPE_EXIT { ReleaseLinkMeshSource(Source.Get()); };
    FAssetCompilingManager::Get().FinishCompilationForObjects({Model});
    const FMeshDescription* Original = Model->GetMeshDescription(0);
    const FMeshDescription* Incoming = Source->GetMeshDescription(0);
    if (!Original || !Incoming || Original->Vertices().Num() != Incoming->Vertices().Num()
        || Original->Triangles().Num() != Incoming->Triangles().Num())
        return TEXT("当前模型与 FBX 顶点或三角面数量不同，无法只更新权重。");
    const FReferenceSkeleton& Rig = Model->GetRefSkeleton();
    const FReferenceSkeleton& NewRig = Source->GetRefSkeleton();
    if (Rig.GetRawBoneNum() != NewRig.GetRawBoneNum()) return TEXT("骨骼数量发生变化，未更新权重。");
    for (int32 Index = 0; Index < Rig.GetRawBoneNum(); ++Index)
    {
        if (Rig.GetBoneName(Index) != NewRig.GetBoneName(Index)
            || Rig.GetParentIndex(Index) != NewRig.GetParentIndex(Index)
            || !Rig.GetRawRefBonePose()[Index].Equals(NewRig.GetRawRefBonePose()[Index], 0.0001))
            return TEXT("骨骼层级或参考姿势变化，未更新权重。");
    }
    const FSkeletalMeshConstAttributes Current(*Original);
    const FSkeletalMeshConstAttributes Input(*Incoming);
    const auto Positions = Current.GetVertexPositions();
    const auto NewPositions = Input.GetVertexPositions();
    const auto Slots = Current.GetPolygonGroupMaterialSlotNames();
    const auto NewSlots = Input.GetPolygonGroupMaterialSlotNames();
    const auto UVs = Current.GetVertexInstanceUVs();
    const auto NewUVs = Input.GetVertexInstanceUVs();
    if (UVs.GetNumChannels() != NewUVs.GetNumChannels()) return TEXT("UV 通道数量发生变化。");
    for (const FTriangleID T : Original->Triangles().GetElementIDs())
    {
        if (!Incoming->Triangles().IsValid(T)
            || Slots[Original->GetTrianglePolygonGroup(T)] != NewSlots[Incoming->GetTrianglePolygonGroup(T)])
            return TEXT("模型材质分区发生变化，无法沿用原布料。");
        const auto A = Original->GetTriangleVertexInstances(T);
        const auto B = Incoming->GetTriangleVertexInstances(T);
        for (int32 Corner = 0; Corner < 3; ++Corner)
        {
            if (Original->GetVertexInstanceVertex(A[Corner]) != Incoming->GetVertexInstanceVertex(B[Corner]))
                return TEXT("模型三角面连接顺序发生变化，无法沿用原布料。");
            for (int32 Channel = 0; Channel < UVs.GetNumChannels(); ++Channel)
                if (!UVs.Get(A[Corner], Channel).Equals(NewUVs.Get(B[Corner], Channel), 0.00001f))
                    return TEXT("模型 UV 发生变化，无法只更新权重。");
        }
    }
    // 在原始网格描述的副本上写入默认蒙皮权重，其余属性和附加权重配置保持原样。
    FMeshDescription Updated(*Original);
    FSkeletalMeshAttributes Output(Updated);
    auto TargetWeights = Output.GetVertexSkinWeights();
    const auto InputWeights = Input.GetVertexSkinWeights();
    if (!InputWeights.IsValid() || !TargetWeights.IsValid()) return TEXT("缺少有效的顶点权重。");
    const auto OriginalWeights = Current.GetVertexSkinWeights();
    const auto SourcePoints = Original->VertexAttributes().GetAttributesRef<int32>(MeshAttribute::Vertex::ImportPointIndex);
    TSet<int32> ChangedPoints;
    int32 ChangedVertices = 0;
    TArray<UE::AnimationCore::FBoneWeight> Influences;
    for (const FVertexID V : Original->Vertices().GetElementIDs())
    {
        if (!Incoming->Vertices().IsValid(V) || !Positions[V].Equals(NewPositions[V], 0.0001f))
            return TEXT("顶点位置或编号发生变化，无法只更新权重。");
        Influences.Reset();
        for (const auto& Weight : InputWeights.Get(V))
        {
            if (Weight.GetBoneIndex() >= Rig.GetRawBoneNum()) return TEXT("蒙皮权重引用了无效骨骼。");
            Influences.Add(Weight);
        }
        if (Influences.IsEmpty()) return TEXT("FBX 存在未蒙皮顶点。");
        const auto Old = OriginalWeights.Get(V);
        bool Changed = Old.Num() != Influences.Num();
        for (int32 I = 0; !Changed && I < Influences.Num(); ++I)
            Changed = Old.Get(I).ToInt32() != Influences[I].ToInt32();
        if (Changed)
        {
            TargetWeights.SetRaw(V, Influences);
            ++ChangedVertices;
            ChangedPoints.Add(SourcePoints.IsValid() ? SourcePoints[V] : V.GetValue());
        }
    }
    if (FMD5Hash::HashFile(*SourcePath) != Hash) return TEXT("检查期间 FBX 已更改，请重试。");
    TArray<TArray<uint64>> OriginalMappings;
    if (!AssetHiveSk::CaptureMappings(Model, OriginalMappings)) return TEXT("无法读取原有布料映射。");
    UE_LOG(LogTemp, Display, TEXT("AssetHive skin weights: %d vertices, %d source points, import indices %d"),
        ChangedVertices, ChangedPoints.Num(), SourcePoints.IsValid() ? 1 : 0);
    Model->Modify();
    if (ChangedVertices)
    {
        Model->ModifyMeshDescription(0);
        Model->CreateMeshDescription(0, MoveTemp(Updated));
        Model->CommitMeshDescription(0);
        Model->PostEditChange();
        FAssetCompilingManager::Get().FinishCompilationForObjects({Model});
        TArray<TArray<uint64>> NewMappings;
        if (!AssetHiveSk::CaptureMappings(Model, NewMappings) || OriginalMappings != NewMappings)
            return TEXT("更新权重后布料映射变化，未保存。");
    }
    auto* Data = Model->GetAssetImportData();
    Data->AddFileName(SourcePath, 0);
    if (Data->GetSourceData().SourceFiles.IsEmpty() || Data->GetSourceData().SourceFiles[0].FileHash != Hash)
        return TEXT("检查期间 FBX 已更改，请重试。");
    return {};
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
