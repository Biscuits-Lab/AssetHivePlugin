#include "AssetHiveModelCatalogLibrary.h"
#include "AssetCompilingManager.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ChaosClothAsset/ClothAsset.h"
#include "ChaosClothAsset/ClothAssetSKMClothingAsset.h"
#include "Dataflow/DataflowGraph.h"
#include "Dataflow/DataflowObject.h"
#include "EditorFramework/AssetImportData.h"
#include "Engine/SkeletalMesh.h"
#include "InterchangeManager.h"
#include "InterchangeProjectSettings.h"
#include "InterchangeSourceData.h"
#include "InterchangeTranslatorBase.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "PhysicsAssetUtils.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Serialization/JsonSerializer.h"
#include "SkeletalMeshAttributes.h"
#include "UObject/MetaData.h"
#include "UObject/UnrealType.h"

namespace AssetHiveCloth
{
using FWrapper = UChaosClothAssetSKMClothingAsset;
static const FName Blocks(TEXT("ClothSourceBlocks"));

struct FItem
{
    FString Package, Source, Digest, Physics, State;
    FString PhysicsState = TEXT("kept");
    bool bInitializePhysics = true;
    UChaosClothAsset* Asset = nullptr;
    FWrapper* Binding = nullptr;
    TArray<int32> Sections;
};

// Only seed a new CA or an older, unconfigured SimOnly graph once. A later
// artist edit (including clearing the collision reference) takes precedence.
static constexpr const TCHAR* PhysicsKey = TEXT("AssetHive.ClothPhysicsInitialized");

static bool CanFillEmptyPhysics(UChaosClothAsset* Asset)
{
    auto* Graph = Asset->GetDataflowInstance().GetDataflowAsset();
    if (!Graph || !Graph->IsIn(Asset) || !Graph->GetDataflow() ||
        !Asset->GetOutermost()->GetMetaData().GetValue(Asset, PhysicsKey).IsEmpty())
        return false;

    // Backfill only the single empty node of a legacy embedded template.
    bool bFound = false;
    for (const auto& Node : Graph->GetDataflow()->GetNodes())
    {
        if (Node->GetType() != FName(TEXT("FChaosClothAssetSetPhysicsAssetNode"))) continue;
        const auto* Prop = FindFProperty<FObjectPropertyBase>(Node->TypedScriptStruct(), TEXT("PhysicsAsset"));
        if (bFound || !Prop || Prop->GetObjectPropertyValue_InContainer(Node.Get())) return false;
        bFound = true;
    }
    return bFound;
}

static FString ResolvePhysics(FItem& Item, USkeletalMesh* Model, UPhysicsAsset*& Out)
{
    const FString& Package = Item.Physics;
    const FString Name = FPackageName::GetShortName(Package);
    if (!Package.StartsWith(TEXT("/Game/")) || !FPackageName::IsValidLongPackageName(Package)
        || !FPackageName::GetLongPackagePath(Package).EndsWith(TEXT("/ClothSim/Collision"))
        || !Name.StartsWith(TEXT("PHYS_")))
        return TEXT("无效的布料碰撞路径 · ") + Package;

    const FString Path = Package + TEXT(".") + Name;
    UObject* Existing = FindObject<UObject>(nullptr, *Path);
    if (FPackageName::DoesPackageExist(Package))
    {
        if (!Existing) Existing = LoadObject<UObject>(nullptr, *Path);
        Out = Cast<UPhysicsAsset>(Existing);
        if (!Out || Out->GetPathName() != Path) return TEXT("碰撞路径已被其他资产占用 · ") + Package;
        Item.PhysicsState = TEXT("linked");
        return {};
    }
    if (Existing) return TEXT("碰撞路径有未保存的资产，请先保存 · ") + Package;

    // Use the editor's native weighted-vertex fitting. This is a separate
    // collision asset for the CA, never the skeletal mesh's main PhysicsAsset.
    auto* Created = NewObject<UPhysicsAsset>(CreatePackage(*Package), *Name, RF_Public | RF_Standalone | RF_Transactional);
    FPhysAssetCreateParams Params;
    Params.GeomType = EFG_Sphyl;
    Params.bCreateConstraints = false;
    FText Reason;
    if (!FPhysicsAssetUtils::CreateFromSkeletalMesh(Created, Model, Params, Reason, false, false)
        || Created->SkeletalBodySetups.IsEmpty())
    {
        Created->ClearFlags(RF_Public | RF_Standalone);
        Created->MarkAsGarbage();
        return TEXT("无法为布料生成碰撞体 · ") + Package + TEXT(" · ") + Reason.ToString();
    }
    Created->MarkPackageDirty();
    FAssetRegistryModule::AssetCreated(Created);
    Out = Created;
    Item.PhysicsState = TEXT("created");
    return {};
}

static FString InitializeGraph(FItem& Item, USkeletalMesh* Model)
{
    auto& Instance = Item.Asset->GetDataflowInstance();
    auto* Graph = Instance.GetDataflowAsset();
    const bool bNew = Item.State == TEXT("created");
    if (!Graph || !Graph->IsIn(Item.Asset) || !Graph->GetDataflow())
        return TEXT("无法初始化内嵌 SimOnly 模板 · ") + Item.Package;
    bool bTransfer = false;
    UPhysicsAsset* Physics = Item.Asset->GetPhysicsAsset();
    for (auto& Node : Graph->GetDataflow()->GetNodes())
    {
        const FString Type = Node->GetType().ToString();
        const bool bSkin = Type == TEXT("FChaosClothAssetTransferSkinWeightsNode");
        if (bSkin ? !bNew : Type != TEXT("FChaosClothAssetSetPhysicsAssetNode")) continue;
        auto* Prop = FindFProperty<FObjectPropertyBase>(Node->TypedScriptStruct(), bSkin ? TEXT("SkeletalMesh") : TEXT("PhysicsAsset"));
        if (!Prop) continue;
        if (!bSkin && !Physics)
        {
            if (Prop->GetObjectPropertyValue_InContainer(Node.Get())) return TEXT("已有碰撞节点与 CA 引用不一致，保留原配置");
            FString Error = ResolvePhysics(Item, Model, Physics);
            if (!Error.IsEmpty()) return Error;
        }
        UObject* Value = bSkin ? static_cast<UObject*>(Model) : Physics;
        if (!Value || !Value->IsA(Prop->PropertyClass)) continue;
        Prop->SetObjectPropertyValue_InContainer(Node.Get(), Value);
        Node->Invalidate();
        bTransfer |= bSkin;
    }
    if ((bNew && !bTransfer) || !Physics || !Instance.UpdateOwnerAsset(true))
        return TEXT("无法初始化 SimOnly 骨骼权重或碰撞节点");
    FAssetCompilingManager::Get().FinishCompilationForObjects({Item.Asset});
    if ((bNew && Item.Asset->GetSkeleton() != Model->GetSkeleton()) || Item.Asset->GetPhysicsAsset() != Physics)
        return TEXT("CA 骨架或碰撞未正确关联");
    Item.Asset->GetOutermost()->GetMetaData().SetValue(Item.Asset, PhysicsKey, TEXT("1"));
    Item.Asset->MarkPackageDirty();
    return {};
}

// Use the project's actual translator stack, including Zion's postprocessor. Change
// folder layout on a transient copy only. Reimport uses the CA's stored pipelines.
static FString Import(FItem& Item)
{
    auto& Manager = UInterchangeManager::GetInterchangeManager();
    UInterchangeSourceData* Data = UInterchangeManager::CreateSourceData(Item.Source);
    const auto* Translator = Manager.GetTranslatorForSourceData(Data);
    if (!Translator) return TEXT("缺少 USD 导入器");
    const auto& Settings = FInterchangeProjectSettingsUtils::GetDefaultImportSettings(false);
    const auto* Stack = Settings.PipelineStacks.Find(FInterchangeProjectSettingsUtils::GetDefaultPipelineStackName(false, *Data));
    if (!Stack) return TEXT("未找到项目的 USD 导入管线");
    FImportAssetParameters Params;
    Params.OverridePipelines = Stack->Pipelines;
    for (const auto& Override : Stack->PerTranslatorPipelines)
    {
        if (Override.Translator.Get() == Translator->GetClass())
        {
            Params.OverridePipelines = Override.Pipelines;
            break;
        }
    }
    bool bZion = false, bChaos = false;
    TStrongObjectPtr<UObject> Local;
    for (auto& Path : Params.OverridePipelines)
    {
        bZion |= Path.ToString().Contains(TEXT("ZionClothImportPipeline"));
        bChaos |= Path.ToString().Contains(TEXT("ChaosClothAssetPipeline"));
        if (!Item.Asset)
        {
            auto* Pipeline = Path.TryLoad();
            if (!Pipeline) return TEXT("无法加载项目管线 ") + Path.ToString();
            auto* Folder = FindFProperty<FBoolProperty>(Pipeline->GetClass(), TEXT("bSceneNameSubFolder"));
            auto* Types = FindFProperty<FBoolProperty>(Pipeline->GetClass(), TEXT("bAssetTypeSubFolders"));
            if (Folder && Types)
            {
                Local.Reset(DuplicateObject(Pipeline, GetTransientPackage()));
                Folder->SetPropertyValue_InContainer(Local.Get(), false);
                Types->SetPropertyValue_InContainer(Local.Get(), false);
                Path = FSoftObjectPath(Local.Get());
            }
        }
    }
    if (!bZion || !bChaos || !FWrapper::OnBuildSimOnlyMapping().IsBound())
        return TEXT("请启用工程的 ZionClothEditor 和 InterchangeOpenUSDChaosClothAsset 管线");
    const bool bExisting = Item.Asset != nullptr;
    auto* Graph = bExisting ? Item.Asset->GetDataflowInstance().GetDataflowAsset() : nullptr;
    auto* Physics = bExisting ? Item.Asset->GetPhysicsAsset() : nullptr;
    if (bExisting)
    {
        if (!Graph) return TEXT("已有 CA 缺少 Dataflow，未覆盖");
        Params.OverridePipelines.Reset();
        Params.ReimportAsset = Item.Asset;
        Params.ReimportSourceIndex = 0;
    }
    Params.bIsAutomated = true;
    Params.bReplaceExisting = bExisting;
    Params.DestinationName = FPackageName::GetShortName(Item.Package);
    TArray<UObject*> Imported;
    if (!Manager.ImportAsset(FPackageName::GetLongPackagePath(Item.Package), Data, Params, Imported)
        || Imported.Num() != 1 || !IsValid(Imported[0]) || !Imported[0]->IsA<UChaosClothAsset>()
        || Imported[0]->GetOutermost()->GetName() != Item.Package || (bExisting && Imported[0] != Item.Asset))
    {
        return TEXT("项目布料导入未生成指定 CA · ") + Item.Package + TEXT(" · ") + (Imported.Num() ? GetPathNameSafe(Imported[0]) : TEXT(""));
    }
    Item.Asset = CastChecked<UChaosClothAsset>(Imported[0]);
    FAssetCompilingManager::Get().FinishCompilationForObjects({Item.Asset});
    auto& Instance = Item.Asset->GetDataflowInstance();
    auto* Current = Instance.GetDataflowAsset();
    if (!Current || !Current->GetDataflow()) return TEXT("SimOnly 模板缺失");
    if (bExisting)
    {
        if (Graph != Current || Physics != Item.Asset->GetPhysicsAsset())
            return TEXT("原有 Dataflow 或碰撞关联发生变化，未保存");
    }
    Item.Asset->MarkPackageDirty();
    Item.State = bExisting ? TEXT("updated") : TEXT("created");
    return {};
}

FString RecoverPoints(const FString& File, const FMeshDescription& Desc, TArray<FName>& Out);

static FString Plan(USkeletalMesh* Model, const FString& PointFile, const TMap<FName, int32>& Owners,
    TArray<FItem>& Items, TArray<FName>& Recovered)
{
    const auto* Desc = Model->GetMeshDescription(0);
    if (!Desc) return TEXT("SK 缺少 LOD0 源网格");
    const auto Tags = Desc->VertexAttributes().GetAttributesRef<FName>(Blocks);
    bool bComplete = Tags.IsValid();
    if (bComplete)
    {
        for (auto Vertex : Desc->Vertices().GetElementIDs())
            if (Tags[Vertex].IsNone()) { bComplete = false; break; }
    }
    if (!bComplete)
    {
        if (PointFile.IsEmpty()) return TEXT("当前 SK 缺少布料区块，请在布料页同时添加带 zionClothPointsV1 的同名 SK FBX");
        FString Error = RecoverPoints(PointFile, *Desc, Recovered);
        if (!Error.IsEmpty()) return Error;
    }
    const auto& LOD = Model->GetImportedModel()->LODModels[0];
    const auto& Points = LOD.GetRawPointIndices();
    TSet<FName> Seen;
    for (int32 Index = 0; Index < LOD.Sections.Num(); ++Index)
    {
        const auto& Section = LOD.Sections[Index];
        int32 Owner = INDEX_NONE;
        for (int32 I = 0; I < Section.NumVertices; ++I)
        {
            uint32 V = Section.BaseVertexIndex + I;
            if (!Points.IsValidIndex(V) || !Desc->Vertices().IsValid(FVertexID(Points[V]))) return TEXT("SK 源点索引无效");
            const FName Block = bComplete ? Tags[FVertexID(Points[V])] : Recovered[Points[V]];
            const int32* Driver = Owners.Find(Block);
            if (!Driver) continue;
            Seen.Add(Block);
            if (Owner != INDEX_NONE && Owner != *Driver) return FString::Printf(TEXT("多个 CA 争用分区 %d"), Index);
            Owner = *Driver;
        }
        if (Owner == INDEX_NONE) continue;
        FItem& Item = Items[Owner];
        const FGuid Bound = Section.ClothingData.AssetGuid;
        if (Bound.IsValid() && (!Item.Binding || Item.Binding->GetAssetGuid() != Bound))
            return FString::Printf(TEXT("分区 %d 已绑定其他布料，保留原关联"), Index);
        Item.Sections.Add(Index);
    }
    for (const auto& Pair : Owners)
        if (!Seen.Contains(Pair.Key)) return TEXT("SK 缺少 USD 驱动区块 · ") + Pair.Key.ToString();
    for (const auto& Item : Items)
        if (Item.Sections.IsEmpty()) return TEXT("未匹配到布料分区 · ") + Item.Package;
    return {};
}

static FString Bind(USkeletalMesh* Model, TArray<FItem>& Items, const TArray<FName>& Recovered)
{
    FScopedSkeletalMeshPostEditChange Edit(Model);
    Model->Modify();
    if (!Recovered.IsEmpty())
    {
        auto* Desc = Model->GetMeshDescription(0);
        if (!Desc->VertexAttributes().HasAttribute(Blocks))
            Desc->VertexAttributes().RegisterAttribute<FName>(Blocks, 1, NAME_None, EMeshAttributeFlags::None);
        auto Tags = Desc->VertexAttributes().GetAttributesRef<FName>(Blocks);
        if (!Tags.IsValid()) return TEXT("布料区块属性类型不兼容");
        for (auto Vertex : Desc->Vertices().GetElementIDs()) Tags[Vertex] = Recovered[Vertex.GetValue()];
        USkeletalMesh::FCommitMeshDescriptionParams Params;
        Params.bUpdateMorphTargets = Params.bUpdateSkinWeightProfiles = false;
        Params.bUpdateVertexAttributes = Params.bUpdateVertexColors = false;
        if (!Model->CommitMeshDescription(0, Params)) return TEXT("布料区块写入失败");
    }
    for (auto& Item : Items)
    {
        if (!Item.Binding)
        {
            const FName Name = MakeUniqueObjectName(Model, UClothingAssetBase::StaticClass(), Item.Asset->GetFName());
            Item.Binding = NewObject<FWrapper>(Model, Name, RF_Transactional);
            Item.Binding->SetAsset(Item.Asset);
            Model->AddClothingAsset(Item.Binding);
        }
        UClothingAssetBase* Binding = Item.Binding;
        auto& LOD = Model->GetImportedModel()->LODModels[0];
        for (int32 Index : Item.Sections)
        {
            auto& Section = LOD.Sections[Index];
            if (Section.ClothingData.AssetGuid.IsValid() && Section.ClothingData.AssetGuid != Binding->GetAssetGuid())
                return TEXT("已有分区关联发生变化");
            if (!Section.ClothingData.AssetGuid.IsValid() || Section.ClothMappingDataLODs.IsEmpty()
                || Section.ClothMappingDataLODs[0].Num() != int32(Section.NumVertices))
            {
                if (!Binding->BindToSkeletalMesh(Model, 0, Index, 0))
                    return FString::Printf(TEXT("项目管线未能绑定分区 %d · %s"), Index, *Item.Package);
                if (Item.State == TEXT("same")) Item.State = TEXT("bound");
            }
            auto& User = LOD.UserSectionsData.FindOrAdd(Section.OriginalDataSectionIndex);
            User.ClothingData = Section.ClothingData;
            User.CorrespondClothAssetIndex = Section.CorrespondClothAssetIndex;
        }
    }
    Model->InvalidateDeriveDataCacheGUID();
    Model->MarkPackageDirty();
    return {};
}

static FString Digest(const UChaosClothAsset* Asset)
{
    const auto* Data = Asset ? Asset->GetAssetImportData() : nullptr;
    if (!Data || Data->GetSourceData().SourceFiles.Num() != 1) return {};
    const auto& Hash = Data->GetSourceData().SourceFiles[0].FileHash;
    return Hash.IsValid() ? LexToString(Hash) : FString();
}

static FString Apply(USkeletalMesh* Model, const FJsonObject& Request, FJsonObject& Reply)
{
    FAssetCompilingManager::Get().FinishCompilationForObjects({Model});
    if (!Model->GetImportedModel() || Model->GetImportedModel()->LODModels.IsEmpty()) return TEXT("SK 缺少 LOD0");
    TArray<FItem> Items;
    TMap<FName, int32> Owners;
    const auto& LOD = Model->GetImportedModel()->LODModels[0];
    bool bChange = false;
    for (const auto& Value : Request.GetArrayField(TEXT("files")))
    {
        auto Row = Value->AsObject();
        if (!Row) return TEXT("布料请求无效");
        int32 Index = Items.AddDefaulted();
        FItem& Item = Items[Index];
        Item.Package = Row->GetStringField(TEXT("package"));
        Item.Source = Row->GetStringField(TEXT("source"));
        Item.Digest = Row->GetStringField(TEXT("md5"));
        Item.Physics = Row->GetStringField(TEXT("phys"));
        if (!Item.Package.StartsWith(TEXT("/Game/")) || !FPackageName::IsValidLongPackageName(Item.Package)
            || !FPackageName::GetShortName(Item.Package).Equals(FPaths::GetBaseFilename(Item.Source), ESearchCase::IgnoreCase))
            return TEXT("CA 名称或路径不匹配");
        const FString Path = Item.Package + TEXT(".") + FPackageName::GetShortName(Item.Package);
        UObject* Object = FindObject<UObject>(nullptr, *Path);
        if (!Object && FPackageName::DoesPackageExist(Item.Package)) Object = LoadObject<UObject>(nullptr, *Path);
        if (Object)
        {
            Item.Asset = Cast<UChaosClothAsset>(Object);
            if (!Item.Asset || Item.Asset->GetPathName() != Path) return TEXT("同名路径不是目标 CA · ") + Path;
            FAssetCompilingManager::Get().FinishCompilationForObjects({Item.Asset});
            if (Item.Asset->GetSkeleton() && Item.Asset->GetSkeleton() != Model->GetSkeleton())
                return TEXT("同名 CA 已用于其他骨架，保留原资产 · ") + Path;
            Item.bInitializePhysics = false;
            if (!Item.Asset->GetPhysicsAsset())
            {
                Item.PhysicsState = TEXT("none");
                Item.bInitializePhysics = CanFillEmptyPhysics(Item.Asset);
            }
            for (UClothingAssetBase* Wrapper : Model->GetMeshClothingAssets())
            {
                auto* Cloth = Cast<FWrapper>(Wrapper);
                if (!Cloth || Cloth->GetAsset() != Item.Asset) continue;
                if (Item.Binding) return TEXT("同一个 CA 存在多份绑定 · ") + Path;
                Item.Binding = Cloth;
            }
            if (Digest(Item.Asset).Equals(Item.Digest, ESearchCase::IgnoreCase)) Item.State = TEXT("same");
            else if (Digest(Item.Asset).IsEmpty()) return TEXT("已有 CA 无有效 USD 导入来源，保留原资产 · ") + Path;
        }
        bChange |= Item.State.IsEmpty() || Item.bInitializePhysics;
        for (const auto& Name : Row->GetArrayField(TEXT("active")))
        {
            const FString Label = Name->AsString();
            if (Label.IsEmpty() || Label.Len() >= NAME_SIZE || Owners.Contains(FName(*Label))) return TEXT("USD 区块重复或无效 · ") + Label;
            Owners.Add(FName(*Label), Index);
        }
    }
    if (Items.IsEmpty()) return TEXT("未选择布料");
    TArray<FName> Recovered;
    FString Error = Plan(Model, Request.GetStringField(TEXT("pointFile")), Owners, Items, Recovered);
    if (!Error.IsEmpty()) return Error;
    bChange |= !Recovered.IsEmpty();
    for (auto& Item : Items)
    {
        for (int32 Index : Item.Sections)
        {
            const auto& S = LOD.Sections[Index];
            bChange |= !S.ClothingData.AssetGuid.IsValid() || S.ClothMappingDataLODs.IsEmpty()
                || S.ClothMappingDataLODs[0].Num() != int32(S.NumVertices);
        }
    }
    if (bChange)
    {
        bool bPartOfMeshImport = false;
        Request.TryGetBoolField(TEXT("partOfMeshImport"), bPartOfMeshImport);
        if (!bPartOfMeshImport && Model->GetOutermost()->IsDirty()) return TEXT("请先保存当前 SK 的编辑再发送布料");
        for (const auto& Item : Items)
            if (Item.Asset && Item.Asset->GetOutermost()->IsDirty()) return TEXT("请先保存 CA 的编辑 · ") + Item.Package;
        for (auto& Item : Items)
        {
            if (Item.State.IsEmpty()) Error = Import(Item);
            if (!Error.IsEmpty()) return Error;
            if (Item.bInitializePhysics) Error = InitializeGraph(Item, Model);
            if (!Error.IsEmpty()) return Error;
            if (!Digest(Item.Asset).Equals(Item.Digest, ESearchCase::IgnoreCase))
                return TEXT("CA 导入来源与发送版本不一致 · ") + Item.Package + TEXT(" · ") + Digest(Item.Asset);
        }
        FAssetCompilingManager::Get().FinishCompilationForObjects({Model});
        Error = Bind(Model, Items, Recovered);
        FAssetCompilingManager::Get().FinishCompilationForObjects({Model});
        if (!Error.IsEmpty()) return Error;
    }
    auto States = MakeShared<FJsonObject>();
    auto PhysicsStates = MakeShared<FJsonObject>();
    for (const auto& Item : Items)
    {
        States->SetStringField(Item.Package, Item.State);
        PhysicsStates->SetStringField(Item.Package, Item.PhysicsState);
    }
    Reply.SetObjectField(TEXT("physicsStates"), PhysicsStates);
    Reply.SetObjectField(TEXT("states"), States);
    Reply.SetBoolField(TEXT("changed"), bChange);
    Reply.SetBoolField(TEXT("recovered"), !Recovered.IsEmpty());
    return {};
}
}

FString UAssetHiveModelCatalogLibrary::ProcessCharacterCloth(USkeletalMesh* Model, const FString& RequestJson)
{
    TSharedPtr<FJsonObject> Request;
    auto Reply = MakeShared<FJsonObject>();
    if (!Model || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(RequestJson), Request) || !Request)
        return TEXT("{\"error\":\"Invalid SK or cloth request\"}");
    const FString Error = AssetHiveCloth::Apply(Model, *Request, *Reply);
    if (!Error.IsEmpty()) Reply->SetStringField(TEXT("error"), Error);
    FString Json;
    FJsonSerializer::Serialize(Reply, TJsonWriterFactory<>::Create(&Json));
    return Json;
}
