#include "AssetHiveImportCommandlet.h"
#include "ZionAssetHiveNaniteImport.h"
#include "AssetHiveSettings.h"
#include "AssetHiveThumbnailRefresh.h"
#include "AssetHiveZion3DMaterials.h"
#include "ZionAssetHiveMaskMaterials.h"
#include "AssetHiveZionPlantReuse.h"

#include "AssetImportTask.h"
#include "Algo/Count.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetToolsModule.h"
#include "ConvexDecompTool.h"
#include "Dom/JsonObject.h"
#include "Engine/StaticMesh.h"
#include "EditorFramework/AssetImportData.h"
#include "Engine/Texture.h"
#include "Engine/Texture2D.h"
#include "Engine/CollisionProfile.h"
#include "Editor.h"
#include "PhysicsEngine/BodySetup.h"
#include "StaticMeshEditorSubsystem.h"
#include "StaticMeshCompiler.h"
#include "StaticParameterSet.h"
#include "UObject/MetaData.h"
#include "Factories/FbxImportUI.h"
#include "Factories/FbxStaticMeshImportData.h"
#include "Factories/TextureFactory.h"
#include "FoliageType_InstancedStaticMesh.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "ImageUtils.h"
#include "Internationalization/Regex.h"
#include "Interfaces/IPluginManager.h"
#include "MaterialEditingLibrary.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "MaterialShared.h"
#include "ShaderCompiler.h"
#endif
#include "MeshDescription.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshOperations.h"
#include "Modules/ModuleManager.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceBasePropertyOverrides.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInterface.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/PackageName.h"
#include "ObjectTools.h"
#include "PixelFormat.h"
#include "TextureCompiler.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/Package.h"
#include "UObject/UObjectHash.h"
#include "UObject/UObjectIterator.h"
#if PLATFORM_WINDOWS
#include <filesystem>
#endif
#include <type_traits>

template <typename T, typename = void>
struct TAssetHiveHasNaniteSettingsAccessor : std::false_type {};

template <typename T>
struct TAssetHiveHasNaniteSettingsAccessor<
    T, std::void_t<decltype(std::declval<T &>().GetNaniteSettings())>>
    : std::true_type {};

// UE 5.7 adds accessors that are absent from the stock 5.6 header.
template <typename T>
static std::enable_if_t<TAssetHiveHasNaniteSettingsAccessor<T>::value,
                        FMeshNaniteSettings *>
GetMutableNaniteSettings(T *StaticMesh) {
  return StaticMesh ? &StaticMesh->GetNaniteSettings() : nullptr;
}

template <typename T>
static std::enable_if_t<!TAssetHiveHasNaniteSettingsAccessor<T>::value,
                        FMeshNaniteSettings *>
GetMutableNaniteSettings(T *StaticMesh) {
  return StaticMesh ? &StaticMesh->NaniteSettings : nullptr;
}


// 仅等待当前贴图的构建；资源更新由 PreEditChange / PostEditChange 驱动。
static void ForceTextureDataReady(UTexture *Texture) {
  if (!Texture) {
    return;
  }
  UTexture *Textures[] = {Texture};
  FTextureCompilingManager::Get().FinishCompilation(Textures);
}

// Imports run on the game thread; keep per-call failure state separate from nested operations.
static thread_local bool GAssetHiveImportFailed = false;
static void FinalizeImportedAsset(UObject* Object) {
  if (!Object) return;
  // Explicit imports remain unsaved even when ordinary dirty marking is suppressed.
  Object->GetOutermost()->SetDirtyFlag(true);
}

// An unsaved asset in the editor is just as much an existing target as a package on disk.
template <typename T>
static bool FindAssetHiveOverwriteTarget(const FString& Path, const FString& Name, T*& Result) {
  UPackage* Package = FindPackage(nullptr, *Path);
  const bool bOnDisk = FPackageName::DoesPackageExist(Path);
  if (bOnDisk) {
    if (!Package) Package = LoadPackage(nullptr, *Path, LOAD_None);
    if (Package) Package->FullyLoad();
  }
  UObject* Object = Package ? FindObject<UObject>(Package, *Name) : nullptr;
  Result = Cast<T>(Object);
  if (!Result && (Object || bOnDisk)) {
    GAssetHiveImportFailed = true;
    UE_LOG(LogTemp, Error, TEXT("AssetHive: 无法按 %s 加载已有目标 %s"), *T::StaticClass()->GetName(), *Path);
  }
  return Object || bOnDisk;
}

struct FAssetHiveDependencyPolicy {
  bool bSelective = false;
  bool bOverwriteMeshes = true;
  bool bOverwriteMaterials = false;
  bool bOverwriteTextures = false;

  bool bCreateMissing = true;
  TSet<const UObject*> Kept;

  bool UpdatesDependencies() const { return bOverwriteMaterials || bOverwriteTextures; }

  template <typename T>
  bool Reuse(const FString& Folder, const FString& Name, T*& Result) {
    if (!bSelective) return false;
    if (FindAssetHiveOverwriteTarget(Folder / Name, Name, Result)) {
      if (Result && ((bOverwriteTextures && Result->IsA(UTexture::StaticClass())) ||
                     (bOverwriteMaterials && Result->IsA(UMaterialInstanceConstant::StaticClass())))) {
        return false;
      }
      if (Result) Kept.Add(Result);
      return true;
    }
    return !bCreateMissing;
  }
};

// The desktop normally stages Common before dispatch. Under selective overwrite it cannot know
// whether a target exists, so stage missing library files only when UE needs a first import.
static bool PrepareAssetHiveCommonForNewMesh() {
  const auto Plugin = IPluginManager::Get().FindPlugin(TEXT("AssetHive"));
  if (!Plugin) return false;
  const FString Source = FPaths::ConvertRelativePathToFull(Plugin->GetContentDir() / TEXT("Common"));
  const FString Dest = FPaths::ProjectContentDir() / TEXT("Common");
  TArray<FString> Files;
  IFileManager& Manager = IFileManager::Get();
  Manager.FindFilesRecursive(Files, *Source, TEXT("*"), true, false);
  for (const FString& File : Files) {
    const FString Target = Dest / File.Mid(Source.Len() + 1);
    if (Manager.FileExists(*Target)) continue;
    Manager.MakeDirectory(*FPaths::GetPath(Target), true);
    const FString Temp = Target + TEXT(".") + FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT(".tmp");
    ON_SCOPE_EXIT { Manager.Delete(*Temp, false, true, true); };
    if (Manager.Copy(*Temp, *File, false) != COPY_OK) return false;
    if (!Manager.Move(*Target, *Temp, false) && !Manager.FileExists(*Target)) return false;
  }
  return Manager.FileExists(*(Dest / TEXT("MaterialInstance/MMI_GeneralMat.uasset")));
}

// Import existing targets in isolation: even a factory that creates embedded materials or
// textures can only create them under the scratch path. No staged asset is saved or bound.
struct FAssetHiveMeshStaging {
  FString Folder;
  TMap<UStaticMesh*, UStaticMesh*> Targets;
  TMap<UObject*, UObject*> Published;

  const FString& GetFolder() {
    if (Folder.IsEmpty()) Folder = TEXT("/Temp/AssetHiveMesh_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
    return Folder;
  }

  // Some model factories emit embedded material/texture assets. Publish just the references
  // of a new mesh, remapping them to same-path project assets before duplicating their owner.
  UObject* PublishNewAsset(UObject* Source, const FString& SourceFolder, const FString& DestFolder) {
    if (UObject** Known = Published.Find(Source)) return *Known;
    const FString SourcePackage = Source->GetPackage()->GetName();
    const FString Relative = SourcePackage.Mid(SourceFolder.Len() + 1);
    const FString PackagePath = DestFolder / Relative;
    UObject* Existing = nullptr;
    if (FindAssetHiveOverwriteTarget(PackagePath, Source->GetName(), Existing)) {
      if (!Existing || !Existing->IsA(Source->GetClass())) return nullptr;
      Published.Add(Source, Existing);
      return Existing;
    }
    Published.Add(Source, nullptr); // A cyclic or invalid embedded dependency fails closed.
    TArray<UObject*> Objects, References;
    GetObjectsWithOuter(Source, Objects);
    Objects.Add(Source);
    FReferenceFinder Finder(References, nullptr, false, true, false, true);
    for (UObject* Object : Objects) Finder.FindReferences(Object);
    for (UObject* Ref : References) {
      if (!Ref || Ref->IsA<UPackage>() || !Ref->GetPackage()->GetName().StartsWith(SourceFolder + TEXT("/"))) continue;
      UObject* Asset = Ref;
      while (Asset->GetOuter() && !Asset->GetOuter()->IsA<UPackage>()) Asset = Asset->GetOuter();
      if (Asset != Source && !PublishNewAsset(Asset, SourceFolder, DestFolder)) return nullptr;
    }
    FObjectDuplicationParameters Params(Source, CreatePackage(*PackagePath));
    Params.DestName = Source->GetFName();
    for (const auto& Entry : Published)
      if (Entry.Value) Params.DuplicationSeed.Add(Entry.Key, Entry.Value);
    TMap<UObject*, UObject*> Copies;
    Params.CreatedObjects = &Copies;
    UObject* Copy = StaticDuplicateObjectEx(Params);
    if (Copy) {
      Published.Append(Copies);
      Published.Add(Source, Copy);
      Copy->SetFlags(RF_Public | RF_Standalone);
      FAssetRegistryModule::AssetCreated(Copy);
      FinalizeImportedAsset(Copy);
    }
    return Copy;
  }
  ~FAssetHiveMeshStaging() {
    if (Folder.IsEmpty()) return;
    IAssetRegistry& Registry = FAssetRegistryModule::GetRegistry();
    // /Temp may be filtered out of the asset registry. Release every unsaved factory output.
    const FString Prefix = Folder + TEXT("/");
    TArray<UPackage*> Packages;
    for (TObjectIterator<UPackage> It; It; ++It) {
      if (It->GetName().StartsWith(Prefix)) Packages.Add(*It);
    }
    for (UPackage* Package : Packages) {
      TArray<UObject*> Objects;
      GetObjectsWithOuter(Package, Objects);
      for (UObject* Object : Objects) {
        if (Object->GetOuter() != Package) continue;
        if (auto* Mesh = Cast<UStaticMesh>(Object)) FStaticMeshCompilingManager::Get().FinishCompilation({Mesh});
        if (auto* Texture = Cast<UTexture>(Object)) ForceTextureDataReady(Texture);
        if (Object->IsAsset()) FAssetRegistryModule::AssetDeleted(Object);
        Object->ClearFlags(RF_Public | RF_Standalone);
        Object->SetFlags(RF_Transient);
      }
      Package->SetDirtyFlag(false);
    }
    TArray<FString> Paths;
    Registry.GetSubPaths(Folder, Paths, true);
    for (const FString& Path : Paths) Registry.RemovePath(Path);
    Registry.RemovePath(Folder);
  }
};

// Keep the destination slot array (including empty bindings and component override indices).
// Section overrides follow the original polygon-group name when the FBX changes slot order.
static bool ReplaceAssetHiveMeshGeometry(UStaticMesh* Target, UStaticMesh* Source,
                                         const FString& SourceFile, const TSet<int32>& BillboardLods) {
  if (!Source->GetMeshDescription(0) || !Source->GetMeshDescription(0)->Triangles().Num()) return false;
  struct FSectionBinding { FMeshSectionInfo Current, Original; };
  TArray<TMap<FName, FSectionBinding>> Bindings;
  Bindings.SetNum(Target->GetNumSourceModels());
  for (int32 Lod = 0; Lod < Bindings.Num(); ++Lod) {
    const FMeshDescription* Mesh = Target->GetMeshDescription(Lod);
    if (!Mesh) continue;
    const auto Names = FStaticMeshConstAttributes(*Mesh).GetPolygonGroupMaterialSlotNames();
    int32 Section = 0;
    for (FPolygonGroupID Group : Mesh->PolygonGroups().GetElementIDs()) {
      if (!Mesh->GetNumPolygonGroupPolygons(Group)) continue;
      const FName Name = Names[Group];
      FSectionBinding Binding;
      Binding.Original.MaterialIndex = Target->GetMaterialIndexFromImportedMaterialSlotName(Name);
      if (Target->GetOriginalSectionInfoMap().IsValidSection(Lod, Section))
        Binding.Original = Target->GetOriginalSectionInfoMap().Get(Lod, Section);
      Binding.Current = Target->GetSectionInfoMap().IsValidSection(Lod, Section)
          ? Target->GetSectionInfoMap().Get(Lod, Section) : Binding.Original;
      Bindings[Lod].Add(Name, Binding);
      ++Section;
    }
  }
  Target->Modify();
  Target->PreEditChange(nullptr);
  Target->SetNumSourceModels(0);
  Target->SetNumSourceModels(Source->GetNumSourceModels());
  Target->GetSectionInfoMap().Clear();
  Target->GetOriginalSectionInfoMap().Clear();
  auto& Slots = Target->GetStaticMaterials();
  for (int32 Lod = 0; Lod < Source->GetNumSourceModels(); ++Lod) {
    auto& To = Target->GetSourceModel(Lod);
    const auto& From = Source->GetSourceModel(Lod);
    To.BuildSettings = From.BuildSettings;
    To.ReductionSettings = From.ReductionSettings;
    To.ScreenSize = From.ScreenSize;
    To.SourceImportFilename = From.SourceImportFilename;
    To.bImportWithBaseMesh = From.bImportWithBaseMesh;
    const FMeshDescription* Incoming = Source->GetMeshDescription(Lod);
    if (!Incoming) continue; // A reduced LOD is built from its base model.
    FMeshDescription* Mesh = Target->CreateMeshDescription(Lod, *Incoming);
    auto Names = FStaticMeshAttributes(*Mesh).GetPolygonGroupMaterialSlotNames();
    int32 Section = 0;
    for (FPolygonGroupID Group : Mesh->PolygonGroups().GetElementIDs()) {
      if (!Mesh->GetNumPolygonGroupPolygons(Group)) continue;
      FName Name = Names[Group];
      const auto* Old = Bindings.IsValidIndex(Lod) ? Bindings[Lod].Find(Name) : nullptr;
      // AssetHive gives the separate Billboard LOD its MI name on first import.
      if (!Old && BillboardLods.Contains(Lod) && Mesh->PolygonGroups().Num() == 1 &&
          Bindings.IsValidIndex(Lod) && Bindings[Lod].Num() == 1) {
        const auto It = Bindings[Lod].CreateConstIterator();
        Names[Group] = Name = It.Key();
        Old = &It.Value();
      }
      int32 Slot = Target->GetMaterialIndexFromImportedMaterialSlotName(Name);
      if (Slot == INDEX_NONE && !Name.IsNone()) {
        Slot = Slots.IndexOfByPredicate([&](const FStaticMaterial& Existing) {
          return Existing.ImportedMaterialSlotName.IsNone() && Existing.MaterialSlotName == Name;
        });
        if (Slot != INDEX_NONE) Slots[Slot].ImportedMaterialSlotName = Name;
      }
      if (Slot == INDEX_NONE)
        Slot = Slots.Add(FStaticMaterial(UMaterial::GetDefaultMaterial(MD_Surface), Name, Name));
      FMeshSectionInfo Default;
      Default.MaterialIndex = Slot;
      Target->GetSectionInfoMap().Set(Lod, Section,
          Old && Slots.IsValidIndex(Old->Current.MaterialIndex) ? Old->Current : Default);
      Target->GetOriginalSectionInfoMap().Set(Lod, Section,
          Old && Slots.IsValidIndex(Old->Original.MaterialIndex) ? Old->Original : Default);
      ++Section;
    }
    Target->CommitMeshDescription(Lod);
  }
  auto& ToNanite = *GetMutableNaniteSettings(Target);
  const auto& FromNanite = *GetMutableNaniteSettings(Source);
  ToNanite.bEnabled = FromNanite.bEnabled;
  ToNanite.KeepPercentTriangles = FromNanite.KeepPercentTriangles;
  ToNanite.ShapePreservation = FromNanite.ShapePreservation;
  ToNanite.bLerpUVs = FromNanite.bLerpUVs;
  Target->SpeedTreeWind = Source->SpeedTreeWind;
  if (UBodySetup* IncomingBody = Source->GetBodySetup(); IncomingBody && IncomingBody->AggGeom.GetElementCount() > 0) {
    Target->CreateBodySetup();
    Target->GetBodySetup()->AggGeom = IncomingBody->AggGeom;
    Target->GetBodySetup()->InvalidatePhysicsData();
  }
  if (auto* Data = Target->GetAssetImportData(); Data && !SourceFile.IsEmpty()) Data->Update(SourceFile);
  Target->PostEditChange();
  FinalizeImportedAsset(Target);
  return true;
}

UAssetHiveImportCommandlet::UAssetHiveImportCommandlet() {
  IsClient = false;
  IsServer = false;
  IsEditor = true;
  LogToConsole = true;
}

static FString MakeSafeObjectName(const FString &Name) {
  FString SafeName = Name;
  SafeName.ReplaceInline(TEXT(" "), TEXT("_"));
  SafeName.ReplaceInline(TEXT("-"), TEXT("_"));
  SafeName.ReplaceInline(TEXT("."), TEXT("_"));
  return SafeName;
}

// Zion 资产的二级目录会被拼进 Unreal 包路径，因此在插件侧再净化一次：
// 逐段去掉非法字符、丢弃空段与 "."/".."（防路径穿越），最多 4 段以免超出
// Windows 路径长度限制。导出侧落盘前已净化，这里作为最后一道防线，
// 保证即使 job 是手工构造的也不会写出越界路径。
static FString SanitizeZionSubfolder(const FString &Value) {
  TArray<FString> Segments;
  FString Normalized = Value;
  Normalized.ReplaceInline(TEXT("\\"), TEXT("/"));
  Normalized.ParseIntoArray(Segments, TEXT("/"), true);
  TArray<FString> SafeSegments;
  for (const FString &Segment : Segments) {
    FString Trimmed = Segment;
    Trimmed.TrimStartAndEndInline();
    if (Trimmed.IsEmpty() || Trimmed == TEXT(".") || Trimmed == TEXT("..")) {
      continue;
    }
    FString Token;
    Token.Reserve(Trimmed.Len());
    for (const TCHAR Character : Trimmed) {
      const bool bAllowed = FChar::IsAlnum(Character) || Character == TEXT('_') ||
                            Character == TEXT('-');
      if (bAllowed) {
        Token.AppendChar(Character == TEXT('-') ? TEXT('_') : Character);
      }
    }
    if (!Token.IsEmpty()) {
      SafeSegments.Add(Token);
    }
    if (SafeSegments.Num() >= 4) {
      break;
    }
  }
  return FString::Join(SafeSegments, TEXT("/"));
}

static FString NormalizeAssetTagToken(const FString &Value) {
  FString Token = Value;
  Token.TrimStartAndEndInline();
  Token.ReplaceInline(TEXT(" "), TEXT(""));
  Token.ReplaceInline(TEXT("_"), TEXT(""));
  Token.ReplaceInline(TEXT("-"), TEXT(""));
  return Token.ToLower();
}

static bool HasAssetTag(const TArray<FString> &Tags, const TCHAR *Expected) {
  const FString ExpectedToken = NormalizeAssetTagToken(Expected);
  return Tags.ContainsByPredicate([&ExpectedToken](const FString &Tag) {
    return NormalizeAssetTagToken(Tag) == ExpectedToken;
  });
}

static void CollectAssetTags(const TSharedPtr<FJsonObject> &AssetObject,
                             TArray<FString> &OutTags) {
  const TCHAR *FieldNames[] = {TEXT("standardAssetTags"), TEXT("tags")};
  for (const TCHAR *FieldName : FieldNames) {
    const TArray<TSharedPtr<FJsonValue>> *Values = nullptr;
    if (!AssetObject->TryGetArrayField(FieldName, Values) || !Values) {
      continue;
    }
    for (const TSharedPtr<FJsonValue> &Value : *Values) {
      if (Value.IsValid() && Value->Type == EJson::String) {
        const FString Tag = Value->AsString().TrimStartAndEnd();
        if (!Tag.IsEmpty()) {
          OutTags.AddUnique(Tag);
        }
      }
    }
  }
}

// 分类专用标签：只信 job 的 standardAssetTags（库元数据的标准 Asset Tag，权威字段）。
//
// 为什么不能直接用 CollectAssetTags 的合并结果分类：导出侧的 tags 字段同时携带由
// assetType / category 派生的泛化词（3D 资产的 "props"、贴花的 "atlas" 等），它们
// 与标准 Asset Tag 同名不同义。合并后 "props" 会先命中 Props 分支，把 Megascans /
// PBRMAX 资产误判成 Props 档——后果是预算降档（次要贴图上限 1024）、对象名带 Prop
// 段、资产落 Props/ 目录，且 ORM 等次要贴图因 <2048 而无法开 VT（UE 会警告
// "expects texture to be Virtual"）。
//
// 兼容与叠加标记：
//   - standardAssetTags 为空（老载荷）时退回合并标签，保持原有兜底行为；
//   - Temp 是叠加标记、历史上可能只写在 tags 里，仍需从合并结果补回来，
//     否则 Temp 目录与 Temp_ 前缀会失效。
static void CollectEnvironmentProfileTags(
    const TSharedPtr<FJsonObject> &AssetObject,
    const TArray<FString> &MergedTags, TArray<FString> &OutTags) {
  OutTags.Reset();
  if (AssetObject.IsValid()) {
    const TArray<TSharedPtr<FJsonValue>> *Values = nullptr;
    if (AssetObject->TryGetArrayField(TEXT("standardAssetTags"), Values) &&
        Values) {
      for (const TSharedPtr<FJsonValue> &Value : *Values) {
        if (Value.IsValid() && Value->Type == EJson::String) {
          const FString Tag = Value->AsString().TrimStartAndEnd();
          if (!Tag.IsEmpty()) {
            OutTags.AddUnique(Tag);
          }
        }
      }
    }
  }
  if (OutTags.Num() == 0) {
    OutTags = MergedTags;
  }
  if (!HasAssetTag(OutTags, TEXT("Temp")) &&
      HasAssetTag(MergedTags, TEXT("Temp"))) {
    OutTags.Add(TEXT("Temp"));
  }
}

// 不透明裁切整批导入时使用 Op 表示：第三方放到资产目录下的 Op 子目录，其他资产目录加 _Op。
// 网格保留原变体名；材质实例加 _Op，便于 masked 与裁切两套 MI 并存。
static FString BuildPlantRepresentationFolder(const FString &AssetFolder,
                                               bool bThirdPartyPlant,
                                               bool bOpaquePlantSet) {
  if (!bOpaquePlantSet) return AssetFolder;
  return bThirdPartyPlant ? AssetFolder / TEXT("Op")
                         : AssetFolder + TEXT("_Op");
}

static bool HasMicroPlantTag(const TArray<FString> &Tags) {
  return HasAssetTag(Tags, TEXT("Micro")) || HasAssetTag(Tags, TEXT("MicroFoliage"));
}

static FString BuildPlantMeshName(const FString &Identifier, const FString &VariantKey) {
  FString Name = TEXT("SM_Env_Foliage");
  if (!Identifier.IsEmpty()) Name += TEXT("_") + Identifier;
  if (!VariantKey.IsEmpty()) Name += TEXT("_") + VariantKey;
  return Name;
}

// 与网格共用标识：Zion 使用资产名，第三方使用库 ID。多组追加源槽名或组号。
static FString BuildPlantMaterialStem(const FString &Identifier, const FString &MaterialName,
                                      int32 GroupId, bool bMultipleGroups) {
  const FString Base = TEXT("Env_Foliage_") + Identifier;
  if (!bMultipleGroups) return Base;
  return Base + TEXT("_") + (MaterialName.IsEmpty()
      ? FString::Printf(TEXT("%03d"), GroupId) : MaterialName);
}

// 3D Plants 导出档案（md §5.2，2026-09-30 插件侧定稿）：路径 / 面数 / Nanite /
// 碰撞 / 纹理预设按标准 Asset Tag 分子类。
// ---------------------------------------------------------------------------
// 合成 SpeedTree 风（Megascans 3D Plants，2026-10-07）
//
// 项目材质 MF_Foliage_Wind_ST 的读取约定（材质侧已确认）：
//   Branch1：UV1=(PackedPosition, PackedDirection)，UV2.r=Weight（恒定读取）
//   Remapped UV3 mode 2: each exact FP32 word uses the top 14 mantissa bits for
//   the original Branch2 codes. The two sign/exponent nibbles carry 8-bit Ripple.
//   UV2.g also retains Ripple for native and legacy material paths.
//
// PackedPosition 按 UnpackInteger3（系数 6/6/7）解码为 (s1/5, q1/5, q0/6)，即归一化
//   锚点位置 x/y 各 6 档、z 7 档；编码时写回 (q0*36 + q1*6 + s1)/256。
// PackedDirection 按 UnpackDirection 解码为 normalize(frac(In/(16,1,0.0625))*2-1)，
//   In∈[0,16) 只有 1 个自由度，编码时枚举档位取最接近目标方向的解。
// SpeedTree 语义（SpeedTreeCommon.ush）：UV1.y 同时是摆动方向（UnpackNormalFromFloat(fOffset)
//   → vWindVector）与振荡相位（Oscillate 的 fOffset）。实测 ThickGrassTall 每片叶的 f 散布在
//   6.43..9.62（相位差最多 3.2 弧度），对应解码方向相对生长方向约 ±15°。草叶生长方向几乎一致，
//   若直接编码生长方向，整簇相位相同 -> 同步摆动（“太整体”）。Grass 因此对每片叶的编码值加
//   确定性扰动（JitterGrassWindDirection），Fern/Bush 保持原样。
// UV1/UV2 逐叶对齐 SpeedTree（2026-10-08）：
//   UV1 = (PackedPosition, PackedDirection)  —— PackedPosition 取叶片顶部（ST9 实测），
//     PackedDirection 取逐叶生长方向 + 相位扰动；
//   UV2 = (Branch1Weight, RippleWeight)      —— Weight 取整簇高度归一化（ST9 实测线性），
//     RippleWeight（UV2.g）按风单元锚点散列到 ST 实测幅度区间 0.60~0.90。
//   母材质 MF_SpeedTreeWind_cUSTOM 用 CoordinateIndex=2 的 G 通道缩放 ripple 项，
//   权重恒 0 时整丛只剩 shared/branch1 运动，视觉上就是“叶片粘住”。Grass 的相位锚点取单叶，
//   Fern/Bush 取叶片簇（同簇叶轴与子叶共享相位，避免接缝分离）。
// ---------------------------------------------------------------------------
enum class EPlantSyntheticWind : uint8 {
  None,
  // Megascans Grass：只写 branch1（UV1/UV2），branch2 关闭。
  Branch1,
  // Megascans Bush：branch1 + branch2 重映射到 UV3（Use Remapped UV3）。
  Branch1Branch2UV3,
  // Megascans 蕨类（Fern）：最多 branch1；所有的接触连通片（叶轴 + 全部子叶）强制合并
  // 为同一风单元，与 Grass 的“叶片簇判定”和 Bush 的不合并都不同。
  Fern,
  Herb,
  GroundCover,
  Palm,
  Tree,
};

static bool HasSyntheticBranch2(EPlantSyntheticWind Style) {
  return Style == EPlantSyntheticWind::Branch1Branch2UV3 || Style == EPlantSyntheticWind::Tree ||
         Style == EPlantSyntheticWind::Palm || Style == EPlantSyntheticWind::Herb;
}

// 合成风预设的日志名（导入日志里回报"自动"最终选了什么，便于美术核对）。
static const TCHAR *PlantSyntheticWindName(EPlantSyntheticWind Style) {
  switch (Style) {
    case EPlantSyntheticWind::Tree: return TEXT("Tree");
    case EPlantSyntheticWind::Herb: return TEXT("Herb");
    case EPlantSyntheticWind::GroundCover: return TEXT("Ground Cover");
    case EPlantSyntheticWind::Palm: return TEXT("Palm");
    case EPlantSyntheticWind::Fern:
      return TEXT("Fern");
    case EPlantSyntheticWind::Branch1:
      return TEXT("Grass/Branch1");
    case EPlantSyntheticWind::Branch1Branch2UV3:
      return TEXT("Bush/Branch1+2");
    default:
      return TEXT("无");
  }
}

namespace AssetHivePlantWind {
// 编码范围与材质实例参数一一对应（固定范围，跨资产共享，便于母材质复用）。
constexpr float PositionMin = 0.0f;
constexpr float PositionRange = 1.0f;
constexpr float DirectionMin = 0.0f;
constexpr float DirectionRange = 16.0f;
constexpr float WeightMin = 0.0f;
constexpr float WeightRange = 1.0f;

// UnpackInteger3 系数 6/6/7 → x/y 各 6 档、z 7 档；档位基数为 6。
constexpr int32 PositionStepsX = 5;
constexpr int32 PositionStepsY = 5;
constexpr int32 PositionStepsZ = 6;
constexpr int32 PositionLevelBase = 6;

// UV3 的分档：位置/方向 10bit，权重 8bit。
constexpr int32 UV3CodeMax = 1023;
constexpr int32 UV3WeightCodeMax = 255;

const TCHAR *const SwitchUseRemappedUV3 = TEXT("Use Remapped UV3");
const FName ScalarUV3BoundsMode(TEXT("UV3 Remap Bounds Mode"));
constexpr float DefaultUV3BoundsMode = 2.f;
const TCHAR *const SwitchBranch1Enable = TEXT("Branch1Enable");
const TCHAR *const SwitchBranch2Enable = TEXT("Branch2Enable");
const TCHAR *const SwitchHasBranch2Data = TEXT("HasBranch2Data_Internal");
const TCHAR *const ScalarPositionMin = TEXT("xMin");
const TCHAR *const ScalarPositionRange = TEXT("xMax");
const TCHAR *const ScalarDirectionMin = TEXT("yMin");
const TCHAR *const ScalarDirectionRange = TEXT("yMax");
const TCHAR *const ScalarWeightMin = TEXT("wMin");
const TCHAR *const ScalarWeightRange = TEXT("wMax");
// UV2.g = RippleWeight。SpeedTree 原生把 ripple 权重写在 UV2.g
// （Engine 侧 SpeedTreeImportFactory.cpp:3069 -> UV2 = (BranchWind1.z, RippleWeight)）；
// 本项目母材质 MF_SpeedTreeWind_cUSTOM 用 CoordinateIndex=2 的 G 通道缩放 ripple 项
// （Multiply_19 / Multiply_7）。权重恒 0 时整丛只剩 shared/branch1 运动，叶片就会"粘住"。
const TCHAR *const SwitchRippleEnable = TEXT("RippleEnable");
// 基础风力标量：由材质实例直接写入，不再依赖母材质默认值与 TA 手填；
// 与项目 GrassBend / MF_SpeedTreeWind_cUSTOM 的参数名逐字对应。
const TCHAR *const ScalarBranch1Bend = TEXT("Branch1Bend");
const TCHAR *const ScalarBranch1Oscillation = TEXT("Branch1Oscillation");
const TCHAR *const ScalarBranch1StretchLimit = TEXT("Branch1StretchLimit");
const TCHAR *const ScalarSharedBend = TEXT("SharedBend");
const TCHAR *const ScalarSharedOscillation = TEXT("SharedOscillation");
// ST Games layer amplitudes in the Zion material's units. Force, current/previous
// clocks and frequency filtering stay with the project wind field.
struct FBranchMotion {
  float Bend, Oscillation, Speed, Turbulence, Flexibility, Independence, Stretch;
};
struct FMotionAmplitudes {
  float ReferenceHeight, SharedStartHeight, ScanResponse;
  FBranchMotion Shared, Primary, Secondary;
  float RipplePlanar, RippleDirectional, RippleSpeed, RippleIndependence;
};
// Dimensions are centimetres in native Game Wind exports. Speeds multiply the live
// field clocks. ScanResponse corrects the projected displacement of reconstructed
// supports against native assets captured in the same Zion wind field.
static FMotionAmplitudes MotionAmplitudes(EPlantSyntheticWind Style) {
  const FBranchMotion Off{};
  switch (Style) {
    case EPlantSyntheticWind::Branch1Branch2UV3: // Bush_Hero
      return {178.42f,.02f,0.36f, {25.27f,19.93f,.0434f,1,0,.01f,0}, {27.09f,28.41f,.178f,.8f,.058f,.161f,3.25f},
              {22.19f,30.33f,.201f,.8f,0,.161f,3.47f}, 4.35f,4.35f,.831f,.482f};
    case EPlantSyntheticWind::Tree: // Conifer
      return {2861.54f,.02f,1.00f, {35.83f,10.31f,.0489f,1,0,.01f,0}, {17.55f,10.10f,.028f,.8f,0,.011f,21.66f},
              {8.30f,4.77f,.139f,.8f,0,.011f,10.24f}, 5.69f,15.62f,.457f,.034f};
    case EPlantSyntheticWind::Palm: // Palm_Desktop
      return {1234.38f,0,0.90f, {51.71f,18.40f,.28f,1,0,.01f,0}, {276.40f,262.19f,.205f,1,.05f,.05f,64.46f},
              {65.85f,62.46f,.446f,1,.05f,.075f,15.36f}, 17.03f,24.23f,.31f,.025f};
    case EPlantSyntheticWind::GroundCover:
      return {25.f,.075f,0.02f, {2,2,.163f,1,0,.01f,0}, {4,6,.118f,.8f,0,.585f,.5f}, Off,0,0,0,0};
    case EPlantSyntheticWind::Fern:
      return {68.4f,.075f,2.15f, {10,8,.163f,1,0,.01f,0}, {17,22,.118f,.8f,0,.585f,.92f}, Off,0,0,0,0};
    case EPlantSyntheticWind::Herb:
      // Each lever acts over a supporting branch. Fine movement is restricted to terminal blades.
      return {68.4f,.12f,1.f, {4.8f,7.2f,.16f,1,0,.01f,0}, {6.f,6.6f,.28f,.52f,0,.30f,1.35f},
              {3.f,3.9f,.44f,.55f,0,.42f,.70f}, .48f,.30f,.71f,.28f};
    default: // yegucao_01
      // Scanned blades need a longer local lever than the authored mesh to separate tips from clump sway.
      return {68.40f,.105f,1.f, {17.f,7.69f,.17f,1,0,.01f,0}, {34.f,28.03f,.47f,.8f,0,.72f,7.4f}, Off,0,0,0,0};
  }
}
// 合成 ripple 幅度区间：对齐 SpeedTree 实测（ThickGrassTall 每片叶 0.54~0.86、均值 0.73；
// Grass3/3_001 短草 0.24~0.50），取草类高段并按锚点散列拉开每片叶的幅度。
constexpr float GrassRippleWeightMin = 0.60f;
constexpr float GrassRippleWeightMax = 0.90f;

// 复刻材质侧 frac()（x - floor(x)）。
inline float MaterialFrac(float Value) {
  return Value - FMath::FloorToFloat(Value);
}

inline FVector3f DecodeDirection(float PackedDirection) {
  FVector3f Direction(MaterialFrac(PackedDirection / 16.0f) * 2.0f - 1.0f,
                      MaterialFrac(PackedDirection) * 2.0f - 1.0f,
                      MaterialFrac(PackedDirection * 16.0f) * 2.0f - 1.0f);
  if (!Direction.Normalize()) {
    return FVector3f(0.0f, 0.0f, 1.0f);
  }
  return Direction;
}

// bQuantized=true：只能落在 UV3 的 10bit 档位（branch2）；
// bQuantized=false：UV1.y 是连续浮点，再细化一次搜索（branch1）。
inline float PackDirection(const FVector3f &Direction, bool bQuantized) {
  const FVector3f Target = Direction.GetSafeNormal();
  if (Target.IsNearlyZero()) {
    return 0.0f;
  }
  int32 BestCode = 0;
  float BestDot = -1.0f;
  for (int32 Code = 0; Code <= UV3CodeMax; ++Code) {
    const float Candidate =
        DirectionRange * static_cast<float>(Code) / static_cast<float>(UV3CodeMax);
    const float Dot = FVector3f::DotProduct(DecodeDirection(Candidate), Target);
    if (Dot > BestDot) {
      BestDot = Dot;
      BestCode = Code;
    }
  }
  float Packed =
      DirectionRange * static_cast<float>(BestCode) / static_cast<float>(UV3CodeMax);
  if (bQuantized) {
    return Packed;
  }
  const float Step = DirectionRange / static_cast<float>(UV3CodeMax);
  constexpr int32 RefineSteps = 32;
  for (int32 Index = -RefineSteps; Index <= RefineSteps; ++Index) {
    const float Candidate = FMath::Clamp(
        Packed + Step * static_cast<float>(Index) / RefineSteps, 0.0f,
        DirectionRange);
    const float Dot = FVector3f::DotProduct(DecodeDirection(Candidate), Target);
    if (Dot > BestDot) {
      BestDot = Dot;
      Packed = Candidate;
    }
  }
  return Packed;
}

// 锚点位置 → 32bit 哈希（FNV-1a）。位置量化到 0.01cm，保证同一资产重复导入得到同一相位，
// 裁切网格也能用卡片锚点取回与未裁切网格一致的相位。
// 接触带混合后的方向打包：从原打包值出发做「由粗到细」的局部爬山搜索，
// 避免 PackDirection 全码表扫描（1024+65 次解码）在逐顶点调用时的开销。
inline float PackDirectionNear(const FVector3f &Direction, float Hint) {
  const FVector3f Target = Direction.GetSafeNormal();
  if (Target.IsNearlyZero()) {
    return Hint;
  }
  int32 CenterCode = FMath::Clamp(
      FMath::RoundToInt(Hint / DirectionRange * static_cast<float>(UV3CodeMax)), 0,
      UV3CodeMax);
  float Best = DirectionRange * static_cast<float>(CenterCode) /
               static_cast<float>(UV3CodeMax);
  float BestDot = FVector3f::DotProduct(DecodeDirection(Best), Target);
  static const int32 SearchSteps[] = {64, 16, 4, 1};
  for (const int32 Step : SearchSteps) {
    for (int32 Iteration = 0; Iteration < 8; ++Iteration) {
      int32 NextCode = CenterCode;
      for (const int32 DirectionSign : {-1, 1}) {
        const int32 Code =
            FMath::Clamp(CenterCode + DirectionSign * Step, 0, UV3CodeMax);
        if (Code == CenterCode) {
          continue;
        }
        const float Candidate = DirectionRange * static_cast<float>(Code) /
                                static_cast<float>(UV3CodeMax);
        const float Dot =
            FVector3f::DotProduct(DecodeDirection(Candidate), Target);
        if (Dot > BestDot) {
          BestDot = Dot;
          NextCode = Code;
        }
      }
      if (NextCode == CenterCode) {
        break;
      }
      CenterCode = NextCode;
      Best = DirectionRange * static_cast<float>(CenterCode) /
             static_cast<float>(UV3CodeMax);
    }
  }
  return Best;
}

inline uint32 HashPlantWindAnchor(const FVector3f &Anchor) {
  const uint32 Values[3] = {
      static_cast<uint32>(FMath::RoundToInt(Anchor.X * 100.0f)),
      static_cast<uint32>(FMath::RoundToInt(Anchor.Y * 100.0f)),
      static_cast<uint32>(FMath::RoundToInt(Anchor.Z * 100.0f))};
  uint32 Hash = 2166136261u;
  for (const uint32 Value : Values) {
    for (int32 Shift = 0; Shift < 32; Shift += 8) {
      Hash = (Hash ^ ((Value >> Shift) & 0xFFu)) * 16777619u;
    }
  }
  return Hash;
}

inline float HashToUnitFloat(uint32 Hash) {
  return static_cast<float>(Hash & 0x00FFFFFFu) /
         static_cast<float>(0x01000000u);
}

// UV2.g（RippleWeight）合成值：按风单元锚点确定性散列，落在 SpeedTree 实测区间，
// 使同一片草丛里每片叶的 ripple 幅度不同（SpeedTree 是逐叶烘焙的 per-frond 值）。
inline float PackGrassRippleWeight(const FVector3f &Anchor) {
  return FMath::Lerp(GrassRippleWeightMin, GrassRippleWeightMax,
                     HashToUnitFloat(HashPlantWindAnchor(Anchor) ^ 0x9E3779B9u));
}

// Grass 叶片相位抖动：SpeedTree 的 UV1.y 同时决定摆动方向与振荡相位，草叶生长方向一致时
// 必须靠它错开，否则整簇同步摆动。在生长方向的正交平面内取确定性随机偏移（倾角 <=18°），
// 复现实测 ThickGrassTall 每片叶 f 值 6.43..9.62 的散布；方向仍以生长方向为主，不会乱弯。
inline FVector3f JitterGrassWindDirection(const FVector3f &Anchor,
                                          const FVector3f &Direction) {
  const FVector3f Axis = Direction.GetSafeNormal();
  if (Axis.IsNearlyZero()) {
    return Direction;
  }
  const uint32 Hash = HashPlantWindAnchor(Anchor);
  FVector3f Side = FVector3f::ZeroVector;
  FVector3f Up = FVector3f::ZeroVector;
  Axis.FindBestAxisVectors(Side, Up);
  // 正交平面内两个独立分量：复现 SpeedTree x/y 各自成档的散布，比单一旋转角覆盖更多相位档位。
  constexpr float GrassWindJitterScale = 0.22f;
  const float OffsetX =
      (HashToUnitFloat(Hash) * 2.0f - 1.0f) * GrassWindJitterScale;
  const float OffsetY =
      (HashToUnitFloat(Hash * 2654435761u) * 2.0f - 1.0f) * GrassWindJitterScale;
  const FVector3f Offset = Side * OffsetX + Up * OffsetY;
  const FVector3f Jittered = (Axis + Offset).GetSafeNormal();
  return Jittered.IsNearlyZero() ? Direction : Jittered;
}

// 归一化锚点位置 → UnpackInteger3 的打包值（取值 0..251/256）。
inline float PackPosition(const FVector3f &NormalizedPosition) {
  const int32 LevelZ = FMath::Clamp(
      FMath::RoundToInt(NormalizedPosition.Z * static_cast<float>(PositionStepsZ)), 0,
      PositionStepsZ);
  const int32 LevelY = FMath::Clamp(
      FMath::RoundToInt(NormalizedPosition.Y * static_cast<float>(PositionStepsY)), 0,
      PositionStepsY);
  const int32 LevelX = FMath::Clamp(
      FMath::RoundToInt(NormalizedPosition.X * static_cast<float>(PositionStepsX)), 0,
      PositionStepsX);
  const int32 Packed = LevelZ * PositionLevelBase * PositionLevelBase +
                       LevelY * PositionLevelBase + LevelX;
  return static_cast<float>(Packed) / 256.0f;
}

inline int32 ToUV3Code(float Value, float Min, float Range, int32 CodeMax) {
  if (Range <= KINDA_SMALL_NUMBER) {
    return 0;
  }
  const float Normalized = (Value - Min) / Range;
  return FMath::Clamp(FMath::RoundToInt(Normalized * static_cast<float>(CodeMax)), 0,
                      CodeMax);
}

// UV3.x = lo：方向低 6 位在高 8 位、权重在低 8 位；
// UV3.y = hi：位置 10 位在高 10 位、方向高 4 位在低 4 位。
inline float PackUV3Word(int32 Word, int32 RippleNibble, int32 ExponentBias) {
  const float Magnitude = (1.f + Word / 16384.f) * (1 << (ExponentBias + (RippleNibble & 7)));
  return (RippleNibble & 8) ? -Magnitude : Magnitude;
}

inline FVector2f EncodeUV3(int32 PositionCode, int32 DirectionCode, int32 WeightCode, float Ripple) {
  const int32 Low = (DirectionCode % 64) * 256 + WeightCode;
  const int32 High = PositionCode * 16 + DirectionCode / 64;
  const int32 RippleCode = FMath::RoundToInt(FMath::Clamp(Ripple, 0.f, 1.f) * 255.f);
  return FVector2f(PackUV3Word(Low, RippleCode & 15, 1), PackUV3Word(High, RippleCode >> 4, 0));
}

#if WITH_DEV_AUTOMATION_TESTS
inline uint32 UV3Bits(float Value) {
  uint32 Bits;
  FMemory::Memcpy(&Bits, &Value, sizeof(Bits));
  return Bits;
}
inline int32 UV3Word(float Value) { return (UV3Bits(Value) >> 9) & 16383; }
inline int32 RippleNibble(float Value, int32 Bias) {
  const uint32 Bits = UV3Bits(Value);
  return int32((Bits >> 23) & 255) - 127 - Bias + int32(Bits >> 31) * 8;
}
#endif

// 位置焊接：把距离 <= WeldEpsilon 的重复顶点并入同一并查集组，返回被合并的顶点数量。
// 只用于连通片判定（合成风按片写数据），不修改网格顶点；共享顶点已正常的网格不会有任何变化。
// 逐角拆分的网格（顶点数 = 角数）在这里被还原成按位置连通的片，避免“每三角形一片”导致顶点撕裂。
template <typename TGetPosition>
inline int32 WeldCoincidentVertices(int32 VertexCount, TGetPosition &&GetPosition,
                                   TArray<int32> &Parents, float WeldEpsilon) {
  if (VertexCount <= 0 || WeldEpsilon <= 0.0f) {
    return 0;
  }
  auto FindRoot = [&Parents](int32 Index) {
    while (Parents[Index] != Index) {
      Parents[Index] = Parents[Parents[Index]];
      Index = Parents[Index];
    }
    return Index;
  };
  const float WeldEpsilonSq = WeldEpsilon * WeldEpsilon;
  const float CellSize = WeldEpsilon;
  TMap<FIntVector, TArray<int32>> Grid;
  Grid.Reserve(VertexCount);
  int32 MergedVertices = 0;
  for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
    const FVector3f Position = GetPosition(VertexIndex);
    const FIntVector Key(FMath::FloorToInt(Position.X / CellSize),
                         FMath::FloorToInt(Position.Y / CellSize),
                         FMath::FloorToInt(Position.Z / CellSize));
    bool bWelded = false;
    for (int32 OffsetX = -1; OffsetX <= 1; ++OffsetX) {
      for (int32 OffsetY = -1; OffsetY <= 1; ++OffsetY) {
        for (int32 OffsetZ = -1; OffsetZ <= 1; ++OffsetZ) {
          const TArray<int32> *Candidates =
              Grid.Find(Key + FIntVector(OffsetX, OffsetY, OffsetZ));
          if (!Candidates) {
            continue;
          }
          for (const int32 Candidate : *Candidates) {
            if (FVector3f::DistSquared(Position, GetPosition(Candidate)) >
                WeldEpsilonSq) {
              continue;
            }
            const int32 RootA = FindRoot(VertexIndex);
            const int32 RootB = FindRoot(Candidate);
            if (RootA != RootB) {
              Parents[RootB] = RootA;
            }
            bWelded = true;
          }
        }
      }
    }
    if (bWelded) {
      MergedVertices += 1;
    } else {
      Grid.FindOrAdd(Key).Add(VertexIndex);
    }
  }
  return MergedVertices;
}
// --- 合成风的“原始卡片”参考（2026-10-07）-------------------------------------
// 不透明裁切（_OPAQUE）把原始卡片切成大量毫米级碎片：碎片自身的投影跨度极小，若按碎片
// 归一化，权重会在碎片内瞬间走完 0..1，整片被拉成条状（视觉上的顶点撕裂）。因此裁切网格
// 必须回到未裁切的原始卡片网格，用“卡片级”的锚点/方向/投影推导权重。
// Axes are in static-mesh local centimetres. A negative sample position below
// means the vertex belongs to that axis. Descendants sample their parent's
// influence once at the attachment, including leaves attached to a bent twig.
struct FHerbWindAxis {
  FVector3f Base = FVector3f::ZeroVector, Tip = FVector3f::ZeroVector;
  bool bCantileverWeight = false;
  FVector3f Delta() const { return Tip - Base; }
  float Length() const { return Delta().Size(); }
  float Along(const FVector3f& P) const {
    return FMath::Clamp(FVector3f::DotProduct(P - Base, Delta()) /
        FMath::Max(Delta().SizeSquared(), SMALL_NUMBER), 0.f, 1.f);
  }
  float Distance(const FVector3f& P) const { return FVector3f::Dist(P, Base + Along(P) * Delta()); }
  float PrimaryWeight(float Fraction) const {
    // A long, unbranched culm must keep increasing its bending slope toward
    // the tip. SmoothStep flattens at the tip and introduces an S-shaped bend.
    const float T = FMath::Clamp((Fraction - .025f) / .975f, 0.f, 1.f);
    return bCantileverWeight ? .70f * T * T : .70f * FMath::SmoothStep(.025f, 1.f, Fraction);
  }
};
struct FHerbWindBinding {
  FHerbWindAxis Primary, Secondary, Blade;
  FVector3f RootContact = FVector3f::ZeroVector;
  float RootInner = 0.f, RootOuter = 0.f;
  float PrimaryAttachment = 0.f, SecondaryAttachment = 0.f;
  bool bTerminal = false;
};

struct FPlantWindCard {
  // Woody plants map each child card back to its supporting structural group.
  FVector3f SupportBase = FVector3f::ZeroVector;
  FVector3f SupportDirection = FVector3f::UpVector;
  float SupportSpan = 1.f;
  FVector3f BasePosition = FVector3f::ZeroVector;
  FVector3f Direction = FVector3f(0.0f, 0.0f, 1.0f);
  // UV1.x（PackedPosition）用：SpeedTree 实测编码的是叶片“顶部”位置，不是基部。
  FVector3f WindPosition = FVector3f::ZeroVector;
  float MaxProjection = 1.0f;
};

// 原始卡片网格的最近点查询结构（均匀网格 + 点到三角形最近距离）。
// 裁切网格与原始卡片同处一个局部空间，裁切顶点必定落在卡片表面上，最近三角形距离≈0，
// 因此“最近三角形 -> 卡片”的映射是稳定且无歧义的（重叠卡片处只在距离同为 0 时才需取舍）。
struct FPlantWindCardSurface {
  TArray<FVector3f> Positions;
  TArray<uint32> TriangleIndices;  // 每个三角形 3 个顶点索引
  TArray<int32> CardOfTriangle;
  FVector3f BoundsMin = FVector3f::ZeroVector;
  FVector3f BoundsMax = FVector3f::ZeroVector;
  float CellSize = 1.0f;
  float CoarseCellSize = 1.0f;
  TMap<FIntVector, TArray<int32>> TriangleGrid;
  // 二级粗网格（对角线 / 12）：细网格 8 环内未命中时的兜底（覆盖半径约对角线 / 3）。
  TMap<FIntVector, TArray<int32>> CoarseTriangleGrid;
  // UV0 反查（opaque 迁移，2026-10-07）：不透明裁切网格完整继承原始卡片 UV0（实测命中
  // 100%），用「UV 候选 + 3D 位置消歧」确定卡片归属，可以区分间距仅 0.3~0.9mm 的贴合
  // 双层卡片——纯 3D 最近三角形在这些位置会选到相邻层，造成相邻碎片两套参数（WPO 撕裂）。
  TArray<FVector2f> TriangleUVs;  // 每个三角形 3 个顶点的 UV0
  TMap<FIntPoint, TArray<int32>> UVTriangleGrid;
  FVector2f UVBoundsMin = FVector2f::ZeroVector;
  FVector2f UVBoundsMax = FVector2f::ZeroVector;
  float UVCellSize = 1.0f;

  bool IsValid() const { return TriangleIndices.Num() >= 3; }
  int32 NumTriangles() const { return TriangleIndices.Num() / 3; }
  float GetDiagonal() const { return (BoundsMax - BoundsMin).Size(); }

  FIntVector GetCellKeyFor(const FVector3f &Position, float InCellSize) const {
    return FIntVector(
        FMath::FloorToInt((Position.X - BoundsMin.X) / InCellSize),
        FMath::FloorToInt((Position.Y - BoundsMin.Y) / InCellSize),
        FMath::FloorToInt((Position.Z - BoundsMin.Z) / InCellSize));
  }

  FIntVector GetCellKey(const FVector3f &Position) const {
    return GetCellKeyFor(Position, CellSize);
  }

  void BuildGrid() {
    TriangleGrid.Reset();
    CoarseTriangleGrid.Reset();
    if (Positions.Num() == 0 || NumTriangles() == 0) {
      return;
    }
    BoundsMin = FVector3f(TNumericLimits<float>::Max());
    BoundsMax = FVector3f(-TNumericLimits<float>::Max());
    for (const FVector3f &Position : Positions) {
      for (int32 Axis = 0; Axis < 3; ++Axis) {
        BoundsMin[Axis] = FMath::Min(BoundsMin[Axis], Position[Axis]);
        BoundsMax[Axis] = FMath::Max(BoundsMax[Axis], Position[Axis]);
      }
    }
    // 网格分辨率与离线验证一致（对角线 / 96）：裁切顶点基本都在 1 环内命中。
    // 另建对角线 / 12 的粗网格作为兜底（4 环覆盖半径约对角线 / 3）。
    constexpr int32 CellsPerAxis = 96;
    constexpr int32 CoarseCellsPerAxis = 12;
    const float Diagonal = (BoundsMax - BoundsMin).Size();
    CellSize = FMath::Max(Diagonal / static_cast<float>(CellsPerAxis), 1e-3f);
    CoarseCellSize = FMath::Max(Diagonal / static_cast<float>(CoarseCellsPerAxis), 1e-3f);
    TriangleGrid.Reserve(NumTriangles());
    CoarseTriangleGrid.Reserve(NumTriangles());
    for (int32 Triangle = 0; Triangle < NumTriangles(); ++Triangle) {
      FVector3f TriangleMin(TNumericLimits<float>::Max());
      FVector3f TriangleMax(-TNumericLimits<float>::Max());
      for (int32 Corner = 0; Corner < 3; ++Corner) {
        const FVector3f &Position =
            Positions[TriangleIndices[Triangle * 3 + Corner]];
        for (int32 Axis = 0; Axis < 3; ++Axis) {
          TriangleMin[Axis] = FMath::Min(TriangleMin[Axis], Position[Axis]);
          TriangleMax[Axis] = FMath::Max(TriangleMax[Axis], Position[Axis]);
        }
      }
      const FIntVector MinCell = GetCellKey(TriangleMin);
      const FIntVector MaxCell = GetCellKey(TriangleMax);
      for (int32 X = MinCell.X; X <= MaxCell.X; ++X) {
        for (int32 Y = MinCell.Y; Y <= MaxCell.Y; ++Y) {
          for (int32 Z = MinCell.Z; Z <= MaxCell.Z; ++Z) {
            TriangleGrid.FindOrAdd(FIntVector(X, Y, Z)).Add(Triangle);
          }
        }
      }
      const FIntVector CoarseMinCell = GetCellKeyFor(TriangleMin, CoarseCellSize);
      const FIntVector CoarseMaxCell = GetCellKeyFor(TriangleMax, CoarseCellSize);
      for (int32 X = CoarseMinCell.X; X <= CoarseMaxCell.X; ++X) {
        for (int32 Y = CoarseMinCell.Y; Y <= CoarseMaxCell.Y; ++Y) {
          for (int32 Z = CoarseMinCell.Z; Z <= CoarseMaxCell.Z; ++Z) {
            CoarseTriangleGrid.FindOrAdd(FIntVector(X, Y, Z)).Add(Triangle);
          }
        }
      }
    }
  }
  FIntPoint GetUVKeyFor(const FVector2f &UV, float InCellSize) const {
    return FIntPoint(FMath::FloorToInt((UV.X - UVBoundsMin.X) / InCellSize),
                     FMath::FloorToInt((UV.Y - UVBoundsMin.Y) / InCellSize));
  }

  FIntPoint GetUVKey(const FVector2f &UV) const {
    return GetUVKeyFor(UV, UVCellSize);
  }

  // UV 空间均匀网格：每个三角形登记到它 UV 包围盒覆盖的所有格子。
  void BuildUVGrid() {
    UVTriangleGrid.Reset();
    if (NumTriangles() == 0 || TriangleUVs.Num() != NumTriangles() * 3) {
      return;
    }
    UVBoundsMin = FVector2f(TNumericLimits<float>::Max());
    UVBoundsMax = FVector2f(-TNumericLimits<float>::Max());
    for (const FVector2f &UV : TriangleUVs) {
      UVBoundsMin.X = FMath::Min(UVBoundsMin.X, UV.X);
      UVBoundsMin.Y = FMath::Min(UVBoundsMin.Y, UV.Y);
      UVBoundsMax.X = FMath::Max(UVBoundsMax.X, UV.X);
      UVBoundsMax.Y = FMath::Max(UVBoundsMax.Y, UV.Y);
    }
    constexpr int32 UVCellsPerAxis = 128;
    const float Diagonal = (UVBoundsMax - UVBoundsMin).Size();
    UVCellSize = FMath::Max(Diagonal / static_cast<float>(UVCellsPerAxis), 1e-4f);
    UVTriangleGrid.Reserve(NumTriangles());
    for (int32 Triangle = 0; Triangle < NumTriangles(); ++Triangle) {
      FVector2f TriangleMin(TNumericLimits<float>::Max());
      FVector2f TriangleMax(-TNumericLimits<float>::Max());
      for (int32 Corner = 0; Corner < 3; ++Corner) {
        const FVector2f &UV = TriangleUVs[Triangle * 3 + Corner];
        TriangleMin.X = FMath::Min(TriangleMin.X, UV.X);
        TriangleMin.Y = FMath::Min(TriangleMin.Y, UV.Y);
        TriangleMax.X = FMath::Max(TriangleMax.X, UV.X);
        TriangleMax.Y = FMath::Max(TriangleMax.Y, UV.Y);
      }
      const FIntPoint MinCell = GetUVKey(TriangleMin);
      const FIntPoint MaxCell = GetUVKey(TriangleMax);
      const int64 CellCount = static_cast<int64>(MaxCell.X - MinCell.X + 1) *
                              static_cast<int64>(MaxCell.Y - MinCell.Y + 1);
      if (CellCount <= 4096) {
        for (int32 X = MinCell.X; X <= MaxCell.X; ++X) {
          for (int32 Y = MinCell.Y; Y <= MaxCell.Y; ++Y) {
            UVTriangleGrid.FindOrAdd(FIntPoint(X, Y)).Add(Triangle);
          }
        }
      } else {
        // 异常 UV（整图三角形/退化 UV）：只登记角点与中心，避免网格条目爆炸。
        for (int32 Corner = 0; Corner < 3; ++Corner) {
          UVTriangleGrid
              .FindOrAdd(GetUVKey(TriangleUVs[Triangle * 3 + Corner]))
              .AddUnique(Triangle);
        }
        UVTriangleGrid.FindOrAdd(GetUVKey((TriangleMin + TriangleMax) * 0.5f))
            .AddUnique(Triangle);
      }
    }
  }

  // 点是否落在三角形的 UV 区域内（重心坐标，带容差）。
  bool IsInsideTriangleUV(const FVector2f &UV, int32 Triangle) const {
    const FVector2f &A = TriangleUVs[Triangle * 3 + 0];
    const FVector2f &B = TriangleUVs[Triangle * 3 + 1];
    const FVector2f &C = TriangleUVs[Triangle * 3 + 2];
    const float Denominator = (B.X - A.X) * (C.Y - A.Y) - (B.Y - A.Y) * (C.X - A.X);
    if (FMath::Abs(Denominator) < 1e-9f) {
      return false;
    }
    const FVector2f AP = UV - A;
    const float WeightB = (AP.X * (C.Y - A.Y) - AP.Y * (C.X - A.X)) / Denominator;
    const float WeightC = ((B.X - A.X) * AP.Y - (B.Y - A.Y) * AP.X) / Denominator;
    constexpr float Tolerance = 1e-3f;
    return WeightB >= -Tolerance && WeightC >= -Tolerance &&
           (WeightB + WeightC) <= 1.0f + Tolerance;
  }

  // UV0 反查卡片：UV 候选内取 3D 最近三角形（贴合双层卡片靠 UV 区域区分，靠 3D 距离
  // 在候选中消歧）。返回卡片索引；无 UV 网格或 UV 未命中时返回 INDEX_NONE，调用方回退
  // 到 FindNearestTriangle 的 3D 最近三角形。
  int32 FindCardByUV(const FVector2f &UV, const FVector3f &Point,
                     float &OutDistance) const {
    OutDistance = TNumericLimits<float>::Max();
    if (UVTriangleGrid.Num() == 0 || NumTriangles() == 0) {
      return INDEX_NONE;
    }
    const TArray<int32> *Bucket = UVTriangleGrid.Find(GetUVKey(UV));
    if (!Bucket) {
      return INDEX_NONE;
    }
    int32 BestCard = INDEX_NONE;
    float BestDistanceSquared = TNumericLimits<float>::Max();
    for (const int32 Triangle : *Bucket) {
      if (!IsInsideTriangleUV(UV, Triangle)) {
        continue;
      }
      const float DistanceSquared = PointTriangleDistanceSquared(Point, Triangle);
      if (DistanceSquared < BestDistanceSquared) {
        BestDistanceSquared = DistanceSquared;
        BestCard = CardOfTriangle[Triangle];
      }
    }
    if (BestCard != INDEX_NONE) {
      OutDistance = FMath::Sqrt(BestDistanceSquared);
    }
    return BestCard;
  }

  struct FSourcePoint {
    bool bAssigned = false;
    int32 Card = INDEX_NONE;
    int32 Triangle = INDEX_NONE;
    FVector3f Barycentric = FVector3f::ZeroVector;
    double ErrorSquared = TNumericLimits<double>::Max();
  };

  // Both position and UV0 are affine on the original FBX face. Find the point
  // satisfying both in one barycentric frame, including points on a UV seam.
  FSourcePoint ProjectCutPoint(const FVector3f& Point, const FVector2f& UV, int32 PreferredCard, int32 RequiredCard = INDEX_NONE) const {
    FSourcePoint Best;
    if (TriangleUVs.Num() != TriangleIndices.Num()) return Best;
    // Express UV and position errors in mesh units before comparing faces.
    const double UVScale = FMath::Max(double(GetDiagonal()), UE_DOUBLE_SMALL_NUMBER);
    const float Radius = CellSize * 0.25f;
    const double MaxError = FMath::Square(double(Radius));
    const double Tie = FMath::Square(UVScale * 1.e-7);
    const auto Visit = [&](int32 T) {
      if (RequiredCard != INDEX_NONE && CardOfTriangle[T] != RequiredCard) return;
      const int32 I = T * 3;
      const FVector3d A(Positions[TriangleIndices[I]]);
      const FVector3d AB = FVector3d(Positions[TriangleIndices[I+1]]) - A;
      const FVector3d AC = FVector3d(Positions[TriangleIndices[I+2]]) - A;
      const FVector3d AP = FVector3d(Point) - A;
      const FVector2d U(TriangleUVs[I]);
      const FVector2d UB = (FVector2d(TriangleUVs[I+1]) - U) * UVScale;
      const FVector2d UC = (FVector2d(TriangleUVs[I+2]) - U) * UVScale;
      const FVector2d UP = (FVector2d(UV) - U) * UVScale;
      const double BB = AB.SquaredLength() + UB.SquaredLength();
      const double CC = AC.SquaredLength() + UC.SquaredLength();
      const double BC = AB.Dot(AC) + UB.Dot(UC);
      const double BP = AB.Dot(AP) + UB.Dot(UP);
      const double CP = AC.Dot(AP) + UC.Dot(UP);
      const auto Consider = [&](double B, double C) {
        const double E = (AP - AB*B - AC*C).SquaredLength() + (UP - UB*B - UC*C).SquaredLength();
        if (E > MaxError) return;
        const bool bTie = FMath::Abs(E-Best.ErrorSquared) <= Tie;
        const bool bPreferred = CardOfTriangle[T] == PreferredCard;
        const bool bBestPreferred = Best.Triangle != INDEX_NONE && CardOfTriangle[Best.Triangle] == PreferredCard;
        const bool bWinsTie = (bPreferred != bBestPreferred) ? bPreferred : T < Best.Triangle;
        if ((!bTie && E < Best.ErrorSquared) || (bTie && bWinsTie)) {
          Best.Triangle = T;
          Best.Card = CardOfTriangle[T];
          Best.Barycentric = FVector3f(1.-B-C,B,C);
          Best.ErrorSquared = E;
        }
      };
      const double Det = BB*CC - BC*BC;
      if (Det > BB*CC*1.e-14) {
        const double B = (BP*CC - CP*BC) / Det;
        const double C = (CP*BB - BP*BC) / Det;
        if (B >= 0. && C >= 0. && B+C <= 1.) { Consider(B,C); return; }
      }
      // Outside or degenerate: the closest point is on one of the three edges.
      const auto Segment = [](double P, double L2) { return L2 > 0. ? FMath::Clamp(P/L2,0.,1.) : 0.; };
      Consider(Segment(BP,BB),0.);
      Consider(0.,Segment(CP,CC));
      const double C = Segment(CP-BP+BB-BC,BB+CC-2.*BC);
      Consider(1.-C,C);
    };
    const FIntVector Lo = GetCellKey(Point-FVector3f(Radius)), Hi = GetCellKey(Point+FVector3f(Radius));
    for (int32 X=Lo.X; X<=Hi.X; ++X) {
      for (int32 Y=Lo.Y; Y<=Hi.Y; ++Y) {
        for (int32 Z=Lo.Z; Z<=Hi.Z; ++Z) {
          if (const auto* Triangles = TriangleGrid.Find(FIntVector(X,Y,Z))) {
            for (const int32 Triangle : *Triangles) Visit(Triangle);
          }
        }
      }
    }
    return Best;
  }

  // Fit the entire face. An overlapping card may pass almost exactly through
  // the centroid but fit none of the three corners of the decimated triangle.
  int32 ResolveCutFace(const FVector3f (&P)[3], const FVector2f (&UV)[3], int32 IslandCard,
                       FSourcePoint (&Out)[3]) const {
    const FVector3f Center = (P[0]+P[1]+P[2])/3.f;
    const FVector2f CenterUV = (UV[0]+UV[1]+UV[2])/3.f;
    const auto Middle = ProjectCutPoint(Center,CenterUV,IslandCard);
    const int32 Preferred = Middle.Card != INDEX_NONE ? Middle.Card : IslandCard;
    TArray<int32,TInlineAllocator<5>> Candidates;
    if (Preferred != INDEX_NONE) Candidates.Add(Preferred);
    FSourcePoint Nearest[3];
    for (int32 K=0; K<3; ++K) {
      Nearest[K] = ProjectCutPoint(P[K],UV[K],Preferred);
      if (Nearest[K].Card != INDEX_NONE) Candidates.AddUnique(Nearest[K].Card);
    }
    if (IslandCard != INDEX_NONE) Candidates.AddUnique(IslandCard);
    const double Miss = FMath::Square(double(CellSize)*.25);
    const double Tie = FMath::Square(double(GetDiagonal())*1.e-7);
    double Best = TNumericLimits<double>::Max();
    int32 Owner = INDEX_NONE;
    for (const int32 Card : Candidates) {
      const auto C = Middle.Card == Card ? Middle : ProjectCutPoint(Center,CenterUV,Card,Card);
      double Score = .25 * FMath::Min(C.ErrorSquared,Miss);
      FSourcePoint Hits[3];
      for (int32 K=0; K<3; ++K) {
        Hits[K] = Nearest[K].Card == Card ? Nearest[K] : ProjectCutPoint(P[K],UV[K],Card,Card);
        Score += FMath::Min(Hits[K].ErrorSquared,Miss);
      }
      if (Score < Best - Tie) {
        Best = Score; Owner = Card;
        for (int32 K=0; K<3; ++K) Out[K] = Hits[K];
      }
    }
    return Owner;
  }

  // 点到三角形的最近距离平方（Ericson, Real-Time Collision Detection）。
  float PointTriangleDistanceSquared(const FVector3f &Point, int32 Triangle) const {
    const FVector3f &A = Positions[TriangleIndices[Triangle * 3 + 0]];
    const FVector3f &B = Positions[TriangleIndices[Triangle * 3 + 1]];
    const FVector3f &C = Positions[TriangleIndices[Triangle * 3 + 2]];
    const FVector3f AB = B - A;
    const FVector3f AC = C - A;
    const FVector3f AP = Point - A;
    const float D1 = FVector3f::DotProduct(AB, AP);
    const float D2 = FVector3f::DotProduct(AC, AP);
    if (D1 <= 0.0f && D2 <= 0.0f) {
      return FVector3f::DistSquared(Point, A);
    }
    const FVector3f BP = Point - B;
    const float D3 = FVector3f::DotProduct(AB, BP);
    const float D4 = FVector3f::DotProduct(AC, BP);
    if (D3 >= 0.0f && D4 <= D3) {
      return FVector3f::DistSquared(Point, B);
    }
    const float VC = D1 * D4 - D3 * D2;
    if (VC <= 0.0f && D1 >= 0.0f && D3 <= 0.0f) {
      const float Denominator = D1 - D3;
      const float T = FMath::IsNearlyZero(Denominator) ? 0.0f : D1 / Denominator;
      return FVector3f::DistSquared(Point, A + AB * T);
    }
    const FVector3f CP = Point - C;
    const float D5 = FVector3f::DotProduct(AB, CP);
    const float D6 = FVector3f::DotProduct(AC, CP);
    if (D6 >= 0.0f && D5 <= D6) {
      return FVector3f::DistSquared(Point, C);
    }
    const float VB = D5 * D2 - D1 * D6;
    if (VB <= 0.0f && D2 >= 0.0f && D6 <= 0.0f) {
      const float Denominator = D2 - D6;
      const float T = FMath::IsNearlyZero(Denominator) ? 0.0f : D2 / Denominator;
      return FVector3f::DistSquared(Point, A + AC * T);
    }
    const float VA = D3 * D6 - D5 * D4;
    if (VA <= 0.0f && (D4 - D3) >= 0.0f && (D5 - D6) >= 0.0f) {
      const float Denominator = (D4 - D3) + (D5 - D6);
      const float T = FMath::IsNearlyZero(Denominator) ? 0.0f : (D4 - D3) / Denominator;
      return FVector3f::DistSquared(Point, B + (C - B) * T);
    }
    const float Denominator = VA + VB + VC;
    if (FMath::IsNearlyZero(Denominator)) {
      return FVector3f::DistSquared(Point, A);
    }
    const float V = VB / Denominator;
    const float W = VC / Denominator;
    return FVector3f::DistSquared(Point, A + AB * V + AC * W);
  }

  // 单层网格的环形最近三角形搜索（找到且距离 <= 环半径即提前结束）。
  int32 FindNearestTriangleInGrid(const FVector3f &Point,
                                  const TMap<FIntVector, TArray<int32>> &Grid,
                                  float InCellSize, int32 MaxRings,
                                  float &InOutBestDistanceSquared) const {
    int32 BestTriangle = INDEX_NONE;
    float BestDistanceSquared = InOutBestDistanceSquared;
    if (Grid.Num() == 0) {
      return INDEX_NONE;
    }
    const FIntVector Center = GetCellKeyFor(Point, InCellSize);
    for (int32 Ring = 0; Ring <= MaxRings; ++Ring) {
      for (int32 X = Center.X - Ring; X <= Center.X + Ring; ++X) {
        for (int32 Y = Center.Y - Ring; Y <= Center.Y + Ring; ++Y) {
          for (int32 Z = Center.Z - Ring; Z <= Center.Z + Ring; ++Z) {
            if (Ring > 0 && FMath::Abs(X - Center.X) != Ring &&
                FMath::Abs(Y - Center.Y) != Ring &&
                FMath::Abs(Z - Center.Z) != Ring) {
              continue;
            }
            const TArray<int32> *Bucket = Grid.Find(FIntVector(X, Y, Z));
            if (!Bucket) {
              continue;
            }
            for (const int32 Triangle : *Bucket) {
              const float DistanceSquared =
                  PointTriangleDistanceSquared(Point, Triangle);
              if (DistanceSquared < BestDistanceSquared) {
                BestDistanceSquared = DistanceSquared;
                BestTriangle = Triangle;
              }
            }
          }
        }
      }
      if (BestTriangle != INDEX_NONE &&
          BestDistanceSquared <= FMath::Square(Ring * InCellSize)) {
        break;
      }
    }
    InOutBestDistanceSquared = BestDistanceSquared;
    return BestTriangle;
  }

  // 最近三角形：细网格（对角线 / 96，8 环）优先；未命中时退到粗网格（对角线 / 12，4 环，
  // 覆盖半径约对角线 / 3）兜底——裁切/清理阶段轻微移动过的顶点也能映射回原始卡片，
  // 避免个别顶点回退碎片级推导造成片内两套参数（WPO 撕裂）。
  int32 FindNearestTriangle(const FVector3f &Point, float &OutDistance) const {
    OutDistance = TNumericLimits<float>::Max();
    float BestDistanceSquared = TNumericLimits<float>::Max();
    int32 BestTriangle = FindNearestTriangleInGrid(
        Point, TriangleGrid, CellSize, /*MaxRings=*/8, BestDistanceSquared);
    if (BestTriangle == INDEX_NONE) {
      BestTriangle = FindNearestTriangleInGrid(
          Point, CoarseTriangleGrid, CoarseCellSize, /*MaxRings=*/4,
          BestDistanceSquared);
    }
    if (BestTriangle != INDEX_NONE) {
      OutDistance = FMath::Sqrt(BestDistanceSquared);
    }
    return BestTriangle;
  }

  // 收集 Point 周围 MaxDistance 内的所有卡片（卡 -> 该卡到点的最小距离平方）。
  // 贴合/叠放的多张卡片会同时命中——用于把“同一表面”的裁切碎片统一到同一张卡。
  void CollectNearCards(const FVector3f &Point, float MaxDistance,
                        TMap<int32, float> &OutCardDistanceSquared) const {
    OutCardDistanceSquared.Reset();
    if (MaxDistance <= 0.0f || NumTriangles() == 0 || TriangleGrid.Num() == 0) {
      return;
    }
    const float MaxDistanceSquared = MaxDistance * MaxDistance;
    const int32 MaxRings = FMath::Max(FMath::CeilToInt(MaxDistance / CellSize), 0);
    const FIntVector Center = GetCellKey(Point);
    for (int32 Ring = 0; Ring <= MaxRings; ++Ring) {
      for (int32 X = Center.X - Ring; X <= Center.X + Ring; ++X) {
        for (int32 Y = Center.Y - Ring; Y <= Center.Y + Ring; ++Y) {
          for (int32 Z = Center.Z - Ring; Z <= Center.Z + Ring; ++Z) {
            if (Ring > 0 && FMath::Abs(X - Center.X) != Ring &&
                FMath::Abs(Y - Center.Y) != Ring &&
                FMath::Abs(Z - Center.Z) != Ring) {
              continue;
            }
            const TArray<int32> *Bucket = TriangleGrid.Find(FIntVector(X, Y, Z));
            if (!Bucket) {
              continue;
            }
            for (const int32 Triangle : *Bucket) {
              const float DistanceSquared =
                  PointTriangleDistanceSquared(Point, Triangle);
              if (DistanceSquared > MaxDistanceSquared) {
                continue;
              }
              const int32 CardIndex = CardOfTriangle[Triangle];
              float &BestDistance =
                  OutCardDistanceSquared.FindOrAdd(CardIndex, DistanceSquared);
              BestDistance = FMath::Min(BestDistance, DistanceSquared);
            }
          }
        }
      }
    }
  }
};

// 风单元（连通片 / 卡片）成对键：高 32 位为较小索引，低 32 位为较大索引。
inline uint64 PlantWindUnitPairKey(int32 A, int32 B) {
  const uint32 Low = static_cast<uint32>(A < B ? A : B);
  const uint32 High = static_cast<uint32>(A < B ? B : A);
  return (static_cast<uint64>(Low) << 32) | static_cast<uint64>(High);
}

// 两轴夹角（度）：按 |dot| 取角（反平行视为 0），与原型 angleDeg 同口径。
inline float PlantWindAngleDegrees(const FVector3f &A, const FVector3f &B) {
  const FVector3f NormalizedA = A.GetSafeNormal();
  const FVector3f NormalizedB = B.GetSafeNormal();
  if (NormalizedA.IsNearlyZero() || NormalizedB.IsNearlyZero()) {
    return 0.0f;
  }
  const float Dot = FMath::Clamp(FMath::Abs(FVector3f::DotProduct(NormalizedA, NormalizedB)), 0.0f, 1.0f);
  return FMath::RadiansToDegrees(FMath::Acos(Dot));
}

// 结构接缝顶点对（attach / axial / 被容量判据拒绝的边）：低权重区直接对插，消除茎秆-子叶分离。
struct FPlantWindStructuralSeam {
  int32 VertexA = INDEX_NONE;
  int32 VertexB = INDEX_NONE;
  float BlendWeight = 0.0f;
};

// F5 结构接缝焊接（与原型 fern-rule2.cjs 的 weldSeams 同口径）：
//   1) 两遍扫描（增量网格 + 就地更新）：顶点与贴合半径内、属于其它风单元的已完成顶点做加权平均，
//      同一接缝两侧在第二遍后收敛到同一方向/权重/ripple；非结构接触只在两侧原始权重都 <= 0.7 时
//      参与（叶尖保护），结构接缝不受该门控。
//   2) 结构顶点对（合并边/被拒边/attach/axial）在低权重区（两侧原始权重 <= 0.6）直接对插。
//   3) 真贴合（距离 <= TouchDistance，即 Join 半径）的跨风单元对**不受叶尖权重门控**：两侧本来就
//      在几何上贴着，权重门控只会造成"叶片贴着茎秆、茎秆在动、叶片不动"的可见缝隙。判据从
//      "结构关系"换成"是否真的贴上"，与同一片叶内部的叶尖自由度（由沿轴权重场决定）无关。
//      离线 A/B（原型 fern-rule7.cjs vs rule6，span=0.75）：真贴合对中"焊后顶点风向仍差 ≥15°"的数量
//      由 388 降到 37（32 个跨类别样本）、71 降到 6（28 个蕨类变体），叶尖方向改动上升 ≤0.3pp /
//      ≤2.1pp；`SM_..._04` 由 7 对降到 0 对（其目视症状即叶片与茎秆分离）。
// 返回：被改动的顶点数。
static int32 BlendPlantWindSeams(int32 VertexCount,
                                 const TArray<FVector3f> &Positions,
                                 const TArray<int32> &UnitOfVertex,
                                 const TArray<int32> *ClusterOfUnit,
                                 const TSet<uint64> &StructuralUnitPairs,
                                 const TArray<FPlantWindStructuralSeam> &StructuralSeams,
                                 float ContactDistance,
                                 TArray<FVector3f> &Direction,
                                 TArray<float> &Weight,
                                 TArray<float> &Ripple,
                                 TArray<uint8> &OutBlended,
                                 float NonStructuralTipWeightLimit = 0.7f,
                                 bool bBlendExplicitSeams = true,
                                 float TouchDistance = 0.0f) {
  OutBlended.Init(0, VertexCount);
  if (VertexCount <= 0 || ContactDistance <= 0.0f ||
      Positions.Num() < VertexCount || UnitOfVertex.Num() < VertexCount ||
      Direction.Num() < VertexCount || Weight.Num() < VertexCount ||
      Ripple.Num() < VertexCount) {
    return 0;
  }
  constexpr float StructuralSeamWeightLimit = 0.6f;
  const TArray<float> OriginalWeight = Weight;
  const float Cell = FMath::Max(ContactDistance, 1e-3f);
  const float RadiusSquared = ContactDistance * ContactDistance;
  const float TouchRadiusSquared = TouchDistance > 0.0f ? TouchDistance * TouchDistance : 0.0f;
  const bool bHasClusterMap = ClusterOfUnit != nullptr && ClusterOfUnit->Num() >= UnitOfVertex.Num();
  auto ClusterIndexOfUnit = [&UnitOfVertex, ClusterOfUnit, bHasClusterMap](int32 VertexIndex) -> int32 {
    const int32 UnitIndex = UnitOfVertex[VertexIndex];
    if (UnitIndex == INDEX_NONE) {
      return INDEX_NONE;
    }
    if (bHasClusterMap && ClusterOfUnit->IsValidIndex(UnitIndex)) {
      return (*ClusterOfUnit)[UnitIndex];
    }
    return UnitIndex;
  };
  for (int32 Pass = 0; Pass < 2; ++Pass) {
    TMap<FIntVector, TArray<int32>> Grid;
    Grid.Reserve(VertexCount);
    for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
      const FVector3f Position = Positions[VertexIndex];
      const FIntVector Key(FMath::FloorToInt(Position.X / Cell),
                           FMath::FloorToInt(Position.Y / Cell),
                           FMath::FloorToInt(Position.Z / Cell));
      const int32 UnitIndex = UnitOfVertex[VertexIndex];
      const int32 ClusterIndex = ClusterIndexOfUnit(VertexIndex);
      float SumWeight = 1.0f;
      FVector3f SumDirection = Direction[VertexIndex];
      float SumRipple = Ripple[VertexIndex];
      float SumUnitWeight = Weight[VertexIndex];
      int32 NeighborCount = 0;
      if (UnitIndex != INDEX_NONE) {
        for (int32 OffsetX = -1; OffsetX <= 1; ++OffsetX) {
          for (int32 OffsetY = -1; OffsetY <= 1; ++OffsetY) {
            for (int32 OffsetZ = -1; OffsetZ <= 1; ++OffsetZ) {
              const TArray<int32> *Bucket = Grid.Find(Key + FIntVector(OffsetX, OffsetY, OffsetZ));
              if (!Bucket) {
                continue;
              }
              for (const int32 OtherVertex : *Bucket) {
                const int32 OtherUnit = UnitOfVertex[OtherVertex];
                if (OtherUnit == INDEX_NONE || OtherUnit == UnitIndex) {
                  continue;
                }
                if (ClusterIndexOfUnit(OtherVertex) == ClusterIndex) {
                  continue;
                }
                const float DistanceSquared = FVector3f::DistSquared(Position, Positions[OtherVertex]);
                if (DistanceSquared > RadiusSquared) {
                  continue;
                }
                const bool bStructural =
                    StructuralUnitPairs.Contains(PlantWindUnitPairKey(UnitIndex, OtherUnit));
                // 真贴合（<= Join 半径）的跨风单元对接缝无条件参与：几何上贴着就不该被权重门控挡掉。
                const bool bTouching =
                    TouchRadiusSquared > 0.0f && DistanceSquared <= TouchRadiusSquared;
                if (!bStructural && !bTouching &&
                    FMath::Max(OriginalWeight[VertexIndex], OriginalWeight[OtherVertex]) >
                        NonStructuralTipWeightLimit) {
                  continue;
                }
                const float NeighborWeight = 1.0f - FMath::Sqrt(DistanceSquared) / ContactDistance;
                FVector3f OtherDirection = Direction[OtherVertex];
                if (FVector3f::DotProduct(OtherDirection, Direction[VertexIndex]) < 0.0f) {
                  OtherDirection = -OtherDirection;
                }
                SumWeight += NeighborWeight;
                SumDirection += OtherDirection * NeighborWeight;
                SumRipple += Ripple[OtherVertex] * NeighborWeight;
                SumUnitWeight += Weight[OtherVertex] * NeighborWeight;
                NeighborCount += 1;
              }
            }
          }
        }
      }
      if (NeighborCount > 0) {
        const FVector3f AveragedDirection = SumDirection.GetSafeNormal();
        if (!AveragedDirection.IsNearlyZero()) {
          Direction[VertexIndex] = AveragedDirection;
        }
        Ripple[VertexIndex] = SumRipple / SumWeight;
        Weight[VertexIndex] = SumUnitWeight / SumWeight;
        OutBlended[VertexIndex] = 1;
      }
      Grid.FindOrAdd(Key).Add(VertexIndex);
    }
  }
  for (const FPlantWindStructuralSeam &Seam : StructuralSeams) {
    if (!bBlendExplicitSeams) {
      break;
    }
    if (!Direction.IsValidIndex(Seam.VertexA) || !Direction.IsValidIndex(Seam.VertexB) ||
        Seam.VertexA == Seam.VertexB) {
      continue;
    }
    if (UnitOfVertex[Seam.VertexA] == UnitOfVertex[Seam.VertexB]) {
      continue;
    }
    if (ClusterIndexOfUnit(Seam.VertexA) == ClusterIndexOfUnit(Seam.VertexB)) {
      continue;
    }
    if (FMath::Max(OriginalWeight[Seam.VertexA], OriginalWeight[Seam.VertexB]) >
        StructuralSeamWeightLimit) {
      continue;
    }
    const float BlendWeight = FMath::Clamp(Seam.BlendWeight, 0.0f, 1.0f);
    FVector3f DirectionA = Direction[Seam.VertexA];
    FVector3f DirectionB = Direction[Seam.VertexB];
    if (FVector3f::DotProduct(DirectionA, DirectionB) < 0.0f) {
      DirectionB = -DirectionB;
    }
    Direction[Seam.VertexA] = (DirectionA * (1.0f - BlendWeight) + DirectionB * BlendWeight).GetSafeNormal();
    Direction[Seam.VertexB] = (DirectionB * (1.0f - BlendWeight) + DirectionA * BlendWeight).GetSafeNormal();
    const float WeightA = Weight[Seam.VertexA];
    const float WeightB = Weight[Seam.VertexB];
    Weight[Seam.VertexA] = WeightA * (1.0f - BlendWeight) + WeightB * BlendWeight;
    Weight[Seam.VertexB] = WeightB * (1.0f - BlendWeight) + WeightA * BlendWeight;
    const float RippleA = Ripple[Seam.VertexA];
    const float RippleB = Ripple[Seam.VertexB];
    Ripple[Seam.VertexA] = RippleA * (1.0f - BlendWeight) + RippleB * BlendWeight;
    Ripple[Seam.VertexB] = RippleB * (1.0f - BlendWeight) + RippleA * BlendWeight;
    OutBlended[Seam.VertexA] = 1;
    OutBlended[Seam.VertexB] = 1;
  }
  int32 BlendedCount = 0;
  for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
    BlendedCount += OutBlended[VertexIndex] != 0 ? 1 : 0;
  }
  return BlendedCount;
}

// 卡片刚性场下的接缝处理：**不做跨卡平均**（2026-10-10 定稿）。
//
// 卡片映射（UV0 反查 + 一致性分组）已把每个碎片固定到唯一一张卡片，取该卡片的锚点/方向/沿轴
// 权重场。这张场本身是空间连续的：方向逐卡常量，权重 = 顶点在卡片轴上的投影比例，**同一张卡
// 相邻顶点的权重差实测仅 0.006**；跨卡的相邻碎片方向也基本一致（实测跨接缝 |Δ位移| 0.002~0.024）。
//
// 上一版在这里对贴合的跨卡顶点对做窄带加权平均，但平均的对象是一组**不在同一梯度上的量**：
// 不同卡片的权重场彼此独立、方向编码又存在量化误差，平均结果与带外未被改写的卡片值无法拼接，
// 于是在等化带边缘造出 0.35~0.4 的权重跳变与 20°~40° 的方向跳变，位移差被放大到 0.44~0.93
// （换算成 Branch1Bend=2 时是 0.9~1.9cm 的可见裂口）——这正是"蕨类茎秆与叶片分离、Cotton
// 整株蠕虫状扭曲"的直接来源。离线回归（Lady_Fern_h9ecnwd_03/11/14、Desert_Cotton_l9uj50a_01/05）
// 显示：去掉该等化后跨接缝最大位移差降到 0.010~0.024，且不受资产与卡片数量影响。
//
// 因此本函数保留为占位（调用点仍记录日志），不再改动任何属性。
static int32 EqualizePlantWindCardSeams(int32 VertexCount,
                                        const TArray<FVector3f> &Positions,
                                        const TArray<int32> &UnitOfVertex,
                                        float Radius,
                                        TArray<FVector3f> &Direction,
                                        TArray<float> &Weight,
                                        TArray<float> &Ripple,
                                        TArray<uint8> &OutWelded) {
  // 参数保持原签名，便于需要时恢复等化实现；当前一律不使用。
  (void)Positions;
  (void)UnitOfVertex;
  (void)Radius;
  (void)Direction;
  (void)Weight;
  (void)Ripple;
  // 保持与原实现一致的输出形状（逐顶点 0），调用方仍按 VertexCount 索引。
  OutWelded.Init(0, FMath::Max(VertexCount, 0));
  return 0;
}

} // namespace AssetHivePlantWind

struct FPlantAssetProfile {
  FString SubtypeFolder;  // Vegetation 下的子类目录，未识别时留空
  int32 MaxLOD0Triangles = 0;
  bool bNanite = true;
  bool bHandleCollision = false;
  bool bTrunkCollision = false;
  int32 TextureMaxSize = 2048;
  int32 TextureVTSize = 2048;
  bool bAllowVirtualTexture = true;
  // 合成 SpeedTree 风：仅 Megascans 3D Plants（Grass=branch1；Bush=branch1+branch2→UV3）。
  EPlantSyntheticWind SyntheticWind = EPlantSyntheticWind::None;
};

// PlantCategory 是库元数据里的 category 字段（Megascans 植被类别词表：Shrub / Grass /
// Fern / Flowering Plant / Garden Plant …）。灌木类进 Vegetation/Bush，其余一律进
// Vegetation/Grass —— 未识别的类别不再留空落到 Vegetation 根目录。
static FPlantAssetProfile ResolvePlantAssetProfile(
    const TArray<FString> &Tags, const FString &PlantCategory = FString()) {
  FPlantAssetProfile Profile;
  if (HasMicroPlantTag(Tags)) {
    Profile.SubtypeFolder = TEXT("Micro");
    Profile.MaxLOD0Triangles = 10000;
    Profile.bHandleCollision = true;
    Profile.bNanite = true;
    Profile.TextureMaxSize = 1024;
    Profile.bAllowVirtualTexture = false;
    return Profile;
  }
  // 合成风只针对 Megascans 导入的 3D Plants；st9 等原生资产保持不动。
  const bool bMegascansPlant = HasAssetTag(Tags, TEXT("Megascans"));
  // 类别判定的规范化：去掉空格与连字符后比较，容忍 "Flowering Plant" / "flowering-plant"
  // 这类写法差异。
  FString CategoryToken = PlantCategory;
  CategoryToken.TrimStartAndEndInline();
  CategoryToken.ReplaceInline(TEXT(" "), TEXT(""));
  CategoryToken.ReplaceInline(TEXT("-"), TEXT(""));
  CategoryToken.ReplaceInline(TEXT("_"), TEXT(""));
  CategoryToken = CategoryToken.ToLower();
  // 灌木：库里的类别词是 Shrub，插件与引擎目录约定用 Bush，两种写法都接受。
  const bool bShrubCategory =
      CategoryToken == TEXT("shrub") || CategoryToken == TEXT("bush") ||
      CategoryToken == TEXT("shrubbery");
  // 预设分类 v3（2026-10-16，落地自 275 资产元数据扫描 + 71 资产 F1–F6 实跑）：
  //   这些类别实测适合 Fern 的结构归组（跨簇叶尖对中位：蕨类 1、杂草 6、室内植物 6、
  //   花园植物 8、香草 10、地被 11），此前它们会落到默认分支拿 Grass(branch1)，叶片与叶轴
  //   各成一个风单元，表现为"叶片和茎秆分离"。
  //   仅影响"自动"预设（job 里 plantSyntheticWind=auto）；显式选 grass/bush/fern 仍照旧覆盖。
  const bool bFernWindCategory =
      CategoryToken == TEXT("fern") || CategoryToken == TEXT("herb") ||
      CategoryToken == TEXT("gardenplant") || CategoryToken == TEXT("weed") ||
      CategoryToken == TEXT("groundcover") || CategoryToken == TEXT("houseplant");
  // 标准植被子类优先；仅来源标签的旧 Bridge 记录再按库分类分档。
  const bool bExplicitTree = HasAssetTag(Tags, TEXT("Tree"));
  const bool bExplicitHero = HasAssetTag(Tags, TEXT("HeroFoliage"));
  const bool bExplicitBush = HasAssetTag(Tags, TEXT("Bush")) || HasAssetTag(Tags, TEXT("Shrub"));
  const bool bExplicitGrass = HasAssetTag(Tags, TEXT("Grass"));
  if (bShrubCategory && !(bExplicitTree || bExplicitHero || bExplicitBush || bExplicitGrass)) {
    Profile.SubtypeFolder = TEXT("Bush");
    Profile.MaxLOD0Triangles = 35000;
    Profile.bHandleCollision = true;
    if (bMegascansPlant) {
      Profile.SyntheticWind = EPlantSyntheticWind::Branch1Branch2UV3;
    }
    return Profile;
  }
  if (bExplicitTree || (!bExplicitHero && !bExplicitBush && !bExplicitGrass &&
      (CategoryToken == TEXT("tree") || CategoryToken == TEXT("palm")))) {
    Profile.SubtypeFolder = TEXT("Tree");
    Profile.MaxLOD0Triangles = 100000;
    Profile.bHandleCollision = true;
    Profile.bTrunkCollision = true;
    return Profile;
  }
  if (bExplicitBush && !bExplicitHero) {
    Profile.SubtypeFolder = TEXT("Bush");
    Profile.MaxLOD0Triangles = 35000;
    Profile.bHandleCollision = true;
    if (bMegascansPlant) {
      Profile.SyntheticWind = EPlantSyntheticWind::Branch1Branch2UV3;
    }
    return Profile;
  }
  if (bExplicitGrass && !bExplicitHero) {
    Profile.SubtypeFolder = TEXT("Grass");
    Profile.MaxLOD0Triangles = bMegascansPlant ? 20000 : 10000;
    Profile.bHandleCollision = true;
    if (bMegascansPlant) {
      Profile.SyntheticWind = EPlantSyntheticWind::Branch1;
    }
    return Profile;
  }

  if (bExplicitHero || CategoryToken == TEXT("herofoliage")) {
    Profile.SubtypeFolder = TEXT("HeroFoliage");
    Profile.MaxLOD0Triangles = 200000;
    Profile.bHandleCollision = true;
    Profile.bTrunkCollision = true;
    Profile.TextureMaxSize = 4096;
    return Profile;
  }
  // 其余植被一律进 Vegetation/Grass：不再留空落到 Vegetation 根目录，保证植被导出
  // 位置是确定的。
  Profile.SubtypeFolder = TEXT("Grass");
  if (!PlantCategory.IsEmpty()) {
    // 有库分类说明是带完整分类信息的植被（Megascans）：套用 Grass 档的面数与碰撞设置。
    Profile.MaxLOD0Triangles = bMegascansPlant ? 20000 : 10000;
    Profile.bHandleCollision = true;
    if (bMegascansPlant) {
      Profile.SyntheticWind = bFernWindCategory ? EPlantSyntheticWind::Fern
                                                : EPlantSyntheticWind::Branch1;
    }
  } else {
    // 无库分类的植被（st9 等原生资产）只补目录，不改写面数 / 碰撞 / Nanite 设置，
    // 避免套用 Megascans 的分档预算。
    Profile.MaxLOD0Triangles = 0;
  }
  return Profile;
}

// 口径与软件侧 buildExportModelPlan 一致：模型文件存在且全部为 .fbx。
static bool AssetHasFbxPlantModels(const TSharedPtr<FJsonObject> &AssetObject) {
  if (!AssetObject.IsValid()) {
    return false;
  }
  TArray<FString> ModelFiles;
  const TArray<TSharedPtr<FJsonValue>> *VariantValues = nullptr;
  if (AssetObject->TryGetArrayField(TEXT("modelVariants"), VariantValues) &&
      VariantValues) {
    for (const TSharedPtr<FJsonValue> &Value : *VariantValues) {
      if (!Value.IsValid() || Value->Type != EJson::Object) {
        continue;
      }
      const TSharedPtr<FJsonObject> VariantObject = Value->AsObject();
      if (!VariantObject.IsValid()) {
        continue;
      }
      FString SourceFile;
      if ((VariantObject->TryGetStringField(TEXT("file"), SourceFile) ||
           VariantObject->TryGetStringField(TEXT("path"), SourceFile) ||
           VariantObject->TryGetStringField(TEXT("uri"), SourceFile)) &&
          !SourceFile.IsEmpty()) {
        ModelFiles.AddUnique(SourceFile);
      }
    }
  }
  if (ModelFiles.Num() == 0) {
    const TArray<TSharedPtr<FJsonValue>> *FileValues = nullptr;
    if (AssetObject->TryGetArrayField(TEXT("modelFiles"), FileValues) &&
        FileValues) {
      for (const TSharedPtr<FJsonValue> &Value : *FileValues) {
        if (Value.IsValid() && Value->Type == EJson::String) {
          const FString SourceFile = Value->AsString();
          if (!SourceFile.IsEmpty()) {
            ModelFiles.AddUnique(SourceFile);
          }
        }
      }
    }
  }
  if (ModelFiles.Num() == 0) {
    return false;
  }
  for (const FString &SourceFile : ModelFiles) {
    if (FPaths::GetExtension(SourceFile).ToLower() != TEXT("fbx")) {
      return false;
    }
  }
  return true;
}

struct FEnvironmentAssetProfile {
  FString TypeKey = TEXT("Objects");
  FString TypePrefix;
  bool bUseAssetIdOnly = false;
  FString FolderName = TEXT("Objects");
  bool bBaseFamily = true;
  bool bHighResPreset = true;
  bool bMask = false;
  // 临时件目录以 Temp_ 开头，物件名后追加 _Temp。
  bool bTemp = false;
};

static void ApplyMaskMaterialMode(FEnvironmentAssetProfile& Profile) {
  // 通道组只切换材质流程；分类目录、对象命名与第三方 ID 规则保持原样。
  Profile.bMask = true;
  Profile.bBaseFamily = false;
}

static bool IsThirdPartyAsset(const TArray<FString> &Tags);

static FEnvironmentAssetProfile ResolveEnvironmentAssetProfile(
    const TArray<FString> &Tags) {
  // Temp 是叠加标记、不是互斥分类：带 Temp 的资产仍按其正式标签归类，
  // 只是额外获得 Temp_ 文件夹前缀与 Temp 对象名段。
  // 用内层 lambda 完成分类，最后统一套用 Temp，避免在每个提前 return 处重复处理。
  const bool bTemp = HasAssetTag(Tags, TEXT("Temp"));
  FEnvironmentAssetProfile Profile = [&Tags]() {
    FEnvironmentAssetProfile Resolved;
    // 第三方资产（2026-10-28 定稿）：3D Assets 里凡是第三方（ThirdParty 标准标签，或 tags 里
    // 的 Megascans / PBRMAX 来源标记），**即使另带分类标签**（Props / Kits / Destructible /
    // MEGA）也统一按 **Dressing 档**处理：
    //   分类目录 → Objects（随后由 ResolveThirdPartyCategoryFolder 追加 ThirdParty 层
    //              → Objects/ThirdParty）
    //   命名    → Env_<资产名>_<ID>（不带 Prop / Kit / Dest / MEGA 段，也不退回"只用 ID"）
    //   预设    → Objects 档（主图 2K/4K、次要贴图 2048、达 2K 门槛开 VT）
    // 只带第三方标记、没有分类标签的资产仍走默认 Objects 档，保留旧命名规则
    // （Megascans 来源只用资产 ID，见 ApplyThirdPartyLegacyNaming）。
    const bool bThirdPartyWithCategoryTag =
        IsThirdPartyAsset(Tags) &&
        (HasAssetTag(Tags, TEXT("Props")) ||
         HasAssetTag(Tags, TEXT("Kits")) || HasAssetTag(Tags, TEXT("Kit")) ||
         HasAssetTag(Tags, TEXT("Destructible")));
    if (bThirdPartyWithCategoryTag) {
      Resolved.TypeKey = TEXT("Dressing");
      Resolved.FolderName = TEXT("Objects");
      Resolved.bBaseFamily = true;
      Resolved.bHighResPreset = true;
      return Resolved;
    }
    if (HasAssetTag(Tags, TEXT("Kits")) || HasAssetTag(Tags, TEXT("Kit"))) {
      Resolved.TypeKey = TEXT("Kits");
      Resolved.TypePrefix = TEXT("Kit");
      Resolved.FolderName = TEXT("Kit");
      Resolved.bBaseFamily = true;
      Resolved.bHighResPreset = HasAssetTag(Tags, TEXT("MEGA"));
      return Resolved;
    }
    if (HasAssetTag(Tags, TEXT("Destructible"))) {
      Resolved.TypeKey = TEXT("Destructible");
      Resolved.TypePrefix = TEXT("Destructible");
      Resolved.FolderName = TEXT("Destructible");
      Resolved.bBaseFamily = false;
      Resolved.bHighResPreset = true;
      return Resolved;
    }
    if (HasAssetTag(Tags, TEXT("Props"))) {
      // Temp + Props（2026-10-29 修订）：Temp 只是 Zion 变体与目录层，分类仍按 Props ——
      // 目录 Props/Temp、命名走 Zion 规格（不带 Prop 段、无 _<ID>）、预算按 Props 固定档。
      Resolved.TypeKey = TEXT("Props");
      Resolved.TypePrefix = TEXT("Props");
      Resolved.FolderName = TEXT("Props");
      Resolved.bBaseFamily = true;
      Resolved.bHighResPreset = false;
      return Resolved;
    }
    if (HasAssetTag(Tags, TEXT("Dressing"))) {
      Resolved.TypeKey = TEXT("Dressing");
    } else if (HasAssetTag(Tags, TEXT("Megascans"))) {
      Resolved.TypeKey = TEXT("Megascans");
      Resolved.bUseAssetIdOnly = true;
    } else if (HasAssetTag(Tags, TEXT("PBRMAX"))) {
      Resolved.TypeKey = TEXT("PBRMAX");
    }
    Resolved.FolderName = HasAssetTag(Tags, TEXT("Nature")) && !IsThirdPartyAsset(Tags)
                              ? TEXT("Nature") : TEXT("Objects");
    Resolved.bBaseFamily = true;
    Resolved.bHighResPreset = true;
    return Resolved;
  }();
  Profile.bTemp = bTemp;
  if (bTemp) {
    Profile.bBaseFamily = false;
  }
  return Profile;
}

// 第三方资产判定（2026-10-27 定稿）：标准 Asset Tag 统一用 ThirdParty 标记第三方来源。
// 库侧已把 Megascans / PBRMAX 从标准标签里移除（只作为来源标记留在普通 tags 里，导出
// job 的 tags 仍带着它们），这里把它们一并视为第三方：已入库、尚未补打 ThirdParty 的
// 旧资产不会因为这次标签收敛而换目录。
static bool IsThirdPartyAsset(const TArray<FString> &Tags) {
  return HasAssetTag(Tags, TEXT("ThirdParty")) ||
         HasAssetTag(Tags, TEXT("第三方")) ||
         HasAssetTag(Tags, TEXT("Megascans")) ||
         HasAssetTag(Tags, TEXT("Quixel")) ||
         HasAssetTag(Tags, TEXT("PBRMAX"));
}

// 分类感知第三方（2026-10-28）：标准标签可能只有 Props，而 Megascans / PBRMAX 来源标记
// 只写在普通 tags 里。分类只看 standardAssetTags，会漏掉这类"第三方 Props"，于是补一个
// ThirdParty 标记，让 ResolveEnvironmentAssetProfile 走 Objects 档（目录再追加 ThirdParty）。
static void AddThirdPartyMarkerIfNeeded(const TArray<FString> &MergedTags,
                                        TArray<FString> &ProfileTags) {
  if (IsThirdPartyAsset(MergedTags) &&
      !HasAssetTag(ProfileTags, TEXT("ThirdParty"))) {
    ProfileTags.Add(TEXT("ThirdParty"));
  }
}

// 第三方目录（2026-10-27 定稿）：在**原本的导出路径**末尾再追加一层 ThirdParty，
// 资产文件夹落在这一层下面：
//   3D Assets → Objects/ThirdParty/<资产文件夹>
//   3D Plants → Vegetation/<子类>/ThirdParty/<资产文件夹>（如 Vegetation/Grass/ThirdParty）
//   Surface   → TilableTex/ThirdParty/<资产文件夹>
//   Decal     → Decal/ThirdParty/<资产文件夹>
// 传入的 CategoryFolder 是已经算好的基础分类目录（Objects / Grass / TilableTex / Decal …）。
// 不追加的两种情况：Zion 资产（zionTags 非空，走用户自选的二级目录体系，不按来源分桶）、
// Temp 资产（Temp 是工作状态，优先整批清理，不再叠来源层）。
static FString ResolveThirdPartyCategoryFolder(const FString &CategoryFolder,
                                               bool bThirdPartyAsset,
                                               bool bIsZionAsset, bool bTemp) {
  if (!bThirdPartyAsset || bIsZionAsset || bTemp) {
    return CategoryFolder;
  }
  return CategoryFolder.IsEmpty() ? FString(TEXT("ThirdParty"))
                                  : CategoryFolder / TEXT("ThirdParty");
}

// 仅用于寻找旧版 Temp 子目录。新建资产直接使用各自的分类目录。
static FString ResolveTempCategoryFolder(const FString &CategoryFolder,
                                         bool bTempAsset, bool bIsZionAsset) {
  if (!bTempAsset || bIsZionAsset) {
    return CategoryFolder;
  }
  return CategoryFolder.IsEmpty() ? FString(TEXT("Temp"))
                                  : CategoryFolder / TEXT("Temp");
}

// 第三方扫描资产（2026-10-27）：Megascans / PBRMAX 来源与统一后的 ThirdParty 标签都按
// Dressing 的面数预算处理。标签收紧后来源标记只留在 tags 里，两者都要认。
static bool IsScanSourceTags(const TArray<FString> &Tags) {
  return HasAssetTag(Tags, TEXT("Megascans")) ||
         HasAssetTag(Tags, TEXT("PBRMAX")) ||
         HasAssetTag(Tags, TEXT("ThirdParty")) ||
         HasAssetTag(Tags, TEXT("第三方"));
}

// Zion 资产判定（2026-10-29 提取）：库元数据 zionTags 非空即按 Zion 约定导出。
// 提取成独立函数是为了让"第三方减面预算"在建档前就能排除 Zion 资产。
static bool HasZionTaggedAsset(const TSharedPtr<FJsonObject> &AssetObject) {
  if (!AssetObject.IsValid()) {
    return false;
  }
  const TArray<TSharedPtr<FJsonValue>> *ZionTagValues = nullptr;
  if (!AssetObject->TryGetArrayField(TEXT("zionTags"), ZionTagValues) ||
      !ZionTagValues) {
    return false;
  }
  for (const TSharedPtr<FJsonValue> &Value : *ZionTagValues) {
    FString Tag;
    if (Value.IsValid() && Value->Type == EJson::String &&
        Value->TryGetString(Tag) && !Tag.TrimStartAndEnd().IsEmpty()) {
      return true;
    }
  }
  return false;
}

// 只匹配材质槽名中明确的 _Branch 段，避免把 _Branches、_Branching 当成枝干。
static bool IsZionBushBranchSlotName(const FString &SlotName) {
  const FString Lower = SlotName.TrimStartAndEnd().ToLower();
  int32 SearchIndex = 0;
  while (SearchIndex < Lower.Len()) {
    const int32 Index = Lower.Find(TEXT("_branch"), ESearchCase::CaseSensitive,
                                   ESearchDir::FromStart, SearchIndex);
    if (Index == INDEX_NONE) {
      return false;
    }
    const int32 End = Index + 7;
    if (End == Lower.Len() || !FChar::IsAlnum(Lower[End])) {
      return true;
    }
    SearchIndex = End;
  }
  return false;
}

// 别名只用于父材质角色，保留原始槽名供 Wind 条目一一匹配。
static FString NormalizeZionTreeSlotSuffix(const FString &SlotName) {
  FString Name = SlotName.TrimStartAndEnd().ToLower();
  while (!Name.IsEmpty()) {
    const int32 End = Name.Len();
    int32 Start = End;
    while (Start > 0 && FChar::IsDigit(Name[Start - 1])) --Start;
    if (Start == End || Start == 0 ||
        (Name[Start - 1] != TEXT('_') && Name[Start - 1] != TEXT('.'))) break;
    Name.LeftInline(Start - 1);
  }
  Name.ReplaceInline(TEXT("tilling"), TEXT("tiling"), ESearchCase::CaseSensitive);
  // FBX exporters may separate the bark role and its tiling modifier.
  Name.RemoveFromEnd(TEXT("_Material"), ESearchCase::IgnoreCase);
  Name.ReplaceInline(TEXT("_tiling"), TEXT("tiling"), ESearchCase::CaseSensitive);
  int32 Separator = INDEX_NONE;
  const FString Tail = Name.FindLastChar(TEXT('_'), Separator) ? Name.Mid(Separator + 1) : Name;
  // A source role may be followed by a section name. Keep the old TB/Bark aliases
  // terminal-only and choose the most specific role even if several tokens occur.
  TArray<FString> Parts;
  Name.ParseIntoArray(Parts, TEXT("_"), true);
  for (const TCHAR *Modifier : {TEXT("tilingpom"), TEXT("tiling"), TEXT("")}) {
    const FString Mod(Modifier);
    bool bMatch = Tail == TEXT("tb") + Mod || Tail == TEXT("bark") + Mod;
    for (const TCHAR *Root : {TEXT("trunkbranch"), TEXT("trunk"), TEXT("branch")}) {
      bMatch |= Parts.Contains(FString(Root) + Mod);
    }
    if (bMatch) return Mod.IsEmpty() ? TEXT("TrunkBranch")
        : Mod == TEXT("tiling") ? TEXT("TrunkBranchTiling") : TEXT("TrunkBranchTilingPOM");
  }
  return FString();
}

static FString ResolveTreeWindParent(const FString &MaterialSlotName,
                                     const FString &ImportedMaterialSlotName, FString *OutMaterialSuffix) {
  const FString CurrentSuffix = NormalizeZionTreeSlotSuffix(MaterialSlotName);
  const FString ImportedSuffix = NormalizeZionTreeSlotSuffix(ImportedMaterialSlotName);
  for (const TCHAR *Suffix : {TEXT("TrunkBranchTilingPOM"),
                              TEXT("TrunkBranchTiling"), TEXT("TrunkBranch")}) {
    if (CurrentSuffix == Suffix || ImportedSuffix == Suffix) {
      if (OutMaterialSuffix) *OutMaterialSuffix = Suffix;
      return FString::Printf(
          TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_Tree_ST_%s_VT.MI_Env_Tree_ST_%s_VT"),
          Suffix, Suffix);
    }
  }
  return TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_Tree_ST_VT.MI_Env_Tree_ST_VT");
}

static FString ThirdPartyWindMode(const TSharedPtr<FJsonObject>& Asset) {
  FString Mode;
  Asset->TryGetStringField(TEXT("plantSyntheticWind"), Mode);
  Mode = Mode.TrimStartAndEnd().ToLower();
  if (Mode != TEXT("auto")) return Mode;
  const TSharedPtr<FJsonObject>* Layers = nullptr;
  if (Asset->TryGetObjectField(TEXT("plantWindLayers"), Layers) && Layers && Layers->IsValid() &&
      (*Layers)->TryGetStringField(TEXT("form"), Mode)) return Mode.TrimStartAndEnd().ToLower();
  FString Category;
  Asset->TryGetStringField(TEXT("plantCategory"), Category);
  Category = Category.TrimStartAndEnd().ToLower();
  if (Category == TEXT("tree") || Category == TEXT("palm")) return Category;
  const auto Profile = ResolvePlantAssetProfile({TEXT("Megascans")}, Category);
  if (Profile.SyntheticWind == EPlantSyntheticWind::Branch1Branch2UV3) return TEXT("bush");
  if (Profile.SyntheticWind == EPlantSyntheticWind::Fern) return TEXT("fern");
  return TEXT("grass");
}

static FString ThirdPartyWindSubtype(const FString& Mode) {
  if (Mode == TEXT("bush")) return TEXT("Bush");
  if (Mode == TEXT("tree")) return TEXT("Tree");
  if (Mode == TEXT("grass") || Mode == TEXT("herb") || Mode == TEXT("fern") ||
      Mode == TEXT("palm") || Mode == TEXT("groundcover")) return TEXT("Grass");
  return FString();
}

static FString ResolveZionPlantParentMaterialPath(
    const FString &AssetType, const TSharedPtr<FJsonObject> &AssetObject,
    const FString &MaterialSlotName = FString(),
    const FString &ImportedMaterialSlotName = FString(),
    FString *OutMaterialSuffix = nullptr) {
  if (OutMaterialSuffix) OutMaterialSuffix->Reset();
  if (!AssetType.Equals(TEXT("3dplant"), ESearchCase::IgnoreCase) || !AssetObject.IsValid()) {
    return FString();
  }
  const TArray<TSharedPtr<FJsonValue>> *StandardTags = nullptr;
  bool bMicro = false;
  bool bThirdParty = false;
  bool bBush = false;
  bool bGrass = false;
  bool bTree = false;
  if (AssetObject->TryGetArrayField(TEXT("standardAssetTags"), StandardTags) &&
      StandardTags) {
    for (const TSharedPtr<FJsonValue> &Value : *StandardTags) {
      FString Tag;
      if (Value.IsValid() && Value->Type == EJson::String && Value->TryGetString(Tag)) {
        Tag.TrimStartAndEndInline();
        bMicro |= Tag.Equals(TEXT("Micro"), ESearchCase::IgnoreCase) ||
                  Tag.Equals(TEXT("MicroFoliage"), ESearchCase::IgnoreCase);
        bThirdParty |= Tag.Equals(TEXT("ThirdParty"), ESearchCase::IgnoreCase) ||
                       Tag.Equals(TEXT("Megascans"), ESearchCase::IgnoreCase) ||
                       Tag.Equals(TEXT("PBRMAX"), ESearchCase::IgnoreCase) || Tag == TEXT("第三方");
        bBush |= Tag.Equals(TEXT("Bush"), ESearchCase::IgnoreCase);
        bGrass |= Tag.Equals(TEXT("Grass"), ESearchCase::IgnoreCase);
        bTree |= Tag.Equals(TEXT("Tree"), ESearchCase::IgnoreCase) ||
                 Tag.Equals(TEXT("HeroFoliage"), ESearchCase::IgnoreCase);
      }
    }
  }
  if (bMicro) return TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_Micro_ST_VT.MI_Env_Micro_ST_VT");
  if (bThirdParty) {
    const FString Subtype = ThirdPartyWindSubtype(ThirdPartyWindMode(AssetObject));
    if (Subtype.IsEmpty()) return TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_Foliage_ThirdParty_VT.MI_Env_Foliage_ThirdParty_VT");
    bTree = Subtype == TEXT("Tree");
    bBush = Subtype == TEXT("Bush");
    bGrass = Subtype == TEXT("Grass");
  }
  if (bTree) {
    return ResolveTreeWindParent(MaterialSlotName, ImportedMaterialSlotName, OutMaterialSuffix);
  }
  if (bBush) {
    if (IsZionBushBranchSlotName(MaterialSlotName) ||
        IsZionBushBranchSlotName(ImportedMaterialSlotName)) {
      if (OutMaterialSuffix) *OutMaterialSuffix = TEXT("Branch");
      return TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_Bush_Branch_ST_VT.MI_Env_Bush_Branch_ST_VT");
    }
    return UAssetHiveSettings::GetDefaultPlantBushSTParentMaterialPath();
  }
  if (bGrass) {
    return UAssetHiveSettings::GetDefaultPlantGrassSTParentMaterialPath();
  }
  return FString();
}

// Billboard 沿用普通 LOD 的着色图，通过专用父实例隔离风层开关。
static FString ResolvePlantBillboardParentPath(const FString &NormalParentPath) {
  const FString Package = FPackageName::ObjectPathToPackageName(NormalParentPath);
  FString Name = FPackageName::GetShortName(Package);
  if (Name.Contains(TEXT("_Billboard"))) return NormalParentPath;
  int32 Insert = Name.Find(TEXT("_ST"), ESearchCase::CaseSensitive);
  if (Insert == INDEX_NONE) Insert = Name.Find(TEXT("_VT"), ESearchCase::CaseSensitive);
  if (Insert == INDEX_NONE) Insert = Name.Len();
  Name.InsertAt(Insert, TEXT("_Billboard"));
  return FPaths::GetPath(Package) / Name + TEXT(".") + Name;
}

static void ApplyPlantBillboardWindPolicy(UMaterialInstanceConstant *MI, bool bStatic) {
  if (!MI) return;
  for (const FName Switch : {FName(TEXT("SharedEnable")), FName(TEXT("Branch1Enable")),
       FName(TEXT("Branch2Enable")), FName(TEXT("HasBranch2Data_Internal")),
       FName(TEXT("Use Remapped UV3")), FName(TEXT("RippleEnable")),
       FName(TEXT("RippleShimmerEnable")), FName(TEXT("Interactive"))}) {
    MI->SetStaticSwitchParameterValueEditorOnly(FMaterialParameterInfo(Switch),
        !bStatic && Switch == FName(TEXT("SharedEnable")));
  }
  if (bStatic) {
    // 旧第三方父材质通过标量、向量控制风动；静态档还需关闭这些入口及交互。
    for (const FName Name : {FName(TEXT("SharedBend")), FName(TEXT("SharedOscillation")),
         FName(TEXT("WindField MaxEffect Scale")), FName(TEXT("InteriWind_MaxWPO")),
         FName(TEXT("InterWind Rot Intensity")), FName(TEXT("InterWind Velocity Intensity"))}) {
      float Value;
      if (MI->GetScalarParameterValue(FMaterialParameterInfo(Name), Value))
        MI->SetScalarParameterValueEditorOnly(FMaterialParameterInfo(Name), 0.f);
    }
    FLinearColor Value;
    if (MI->GetVectorParameterValue(FMaterialParameterInfo(TEXT("WindBend Range")), Value))
      MI->SetVectorParameterValueEditorOnly(FMaterialParameterInfo(TEXT("WindBend Range")), FLinearColor::Transparent);
  }
}

// 减面档位（2026-10-29 定稿）：3D Assets 里**第三方 asset tag 统一走 Dressing 档**
// （ThirdParty 标准标签，或 Megascans / PBRMAX 来源标记），只有非第三方资产才按
// Props / Kits / Destructible 这些分类分档；取不到固定档的一律 Dressing 兜底
// （单边 ≥5m 55 万、否则 30 万），与分类/导出的 tag 规则保持一致。
//
// 判定顺序与 ResolveEnvironmentAssetProfile 的分类优先级一致：Kits →
// Destructible → Props；其它标签（Dressing / Objects / 无标签 / Temp / Zion）返回 0。
static int32 ResolveFixedTriangleBudgetFromTags(const TArray<FString> &Tags) {
  if (HasAssetTag(Tags, TEXT("Kits")) || HasAssetTag(Tags, TEXT("Kit"))) {
    return UAssetHiveSettings::GetAsset3DKitsMaxLOD0Triangles();
  }
  if (HasAssetTag(Tags, TEXT("Destructible"))) {
    return UAssetHiveSettings::GetAsset3DDestructibleMaxLOD0Triangles();
  }
  if (HasAssetTag(Tags, TEXT("Props"))) {
    return UAssetHiveSettings::GetAsset3DPropsMaxLOD0Triangles();
  }
  return 0;
}

// Dressing 减面预算的适用判定（2026-10-29 定稿）：3D Assets 里第三方 asset tag 统一走
// Dressing；非第三方才可能拿到分类固定档；取不到固定档的一律 Dressing 兜底。
static bool ShouldApplyDressingTriangleBudget(bool bIs3DAsset,
                                              bool bThirdPartyAsset,
                                              int32 FixedTriangleBudget) {
  if (!bIs3DAsset) {
    return false;
  }
  if (bThirdPartyAsset) {
    return true;
  }
  return FixedTriangleBudget <= 0;
}

// 第三方资产的命名沿用旧规则（2026-10-27 约定）：ThirdParty 只作目录层，**不进对象名**。
// Megascans 来源的 3D 资产历史上是"只用资产 ID"命名（Env_<ID>），标签收紧后来源只留在
// tags 里，这里按来源标记把旧命名补回来；其它第三方来源维持含资产名的旧命名
// （Env_<资产名>_<资产ID>），分类目录名不进名字。
static FEnvironmentAssetProfile ApplyThirdPartyLegacyNaming(
    FEnvironmentAssetProfile Profile, const TArray<FString> &MergedTags) {
  if (Profile.TypeKey.Equals(TEXT("Objects"), ESearchCase::IgnoreCase) &&
      HasAssetTag(MergedTags, TEXT("Megascans"))) {
    Profile.bUseAssetIdOnly = true;
  }
  return Profile;
}

// 3D Assets / Zion 资产目录里的名字可能自带 Env_ 前缀（例如 "Env_diaodeng"",
// 标准 Asset Tag 也可能是 "Env_Prop"）。此时若再拼一次 Env_ 就会得到
// Env_Env_diaodeng_<ID>，网格体/材质实例/贴图三处同时出现重复前缀。
// 这里在拼接前剥掉名字里已有的 Env_（不区分大小写），保证导出名只有一个 Env_。
// 只看名字，不看资产 ID：ID 是稳定的内部标识，不应被前缀规则影响。
static FString StripEnvironmentNamePrefix(const FString &Name) {
  const FString Prefix = TEXT("Env_");
  return Name.StartsWith(Prefix, ESearchCase::IgnoreCase)
             ? Name.RightChop(Prefix.Len())
             : Name;
}

// FolderStem 非空时直接用它做对象名词干，不再按 "名字_ID" 重建。
// 该值来自导出侧的 assetFolderName，已经包含 Zion 的"去 Env_ 前缀 / 不带 ID"规则；
// 两边共用同一个词干，才能保证资产文件夹名与 SM_/T_/MI_ 对象名一致，
// 避免 ID 重复或出现 "__"。
//
// Env_ / Temp_ 属于"对象名前缀层"，不参与词干本身：
//   - 词干开头的 Env_ 一律剥掉，避免与下面的 Env_ 前缀叠成 Env_Env_；
//   - 词干开头的 Temp_ 也剥掉，Temp 段改由 Profile.TypePrefix 统一插入，
//     否则会出现 Temp_Temp_（文件夹的 Temp_ 前缀 + 对象名的 Temp 段各算一次）。
static FString BuildEnvironmentObjectStem(const FEnvironmentAssetProfile &Profile,
                                          const FString &AssetName,
                                          const FString &AssetId,
                                          const FString &FolderStem = FString()) {
  const FString Id = MakeSafeObjectName(AssetId).TrimStartAndEnd();
  const auto StripObjectPrefix = [](const FString &Value) {
    // Env_ / Temp_ 可以任意顺序叠加（Env_Temp_x 或 Temp_Env_x），
    // 循环剥离直到都不匹配，避免只剥一层后仍残留前缀。
    FString Result = Value;
    for (int32 Guard = 0; Guard < 8; ++Guard) {
      if (Result.StartsWith(TEXT("Temp_"), ESearchCase::IgnoreCase)) {
        Result = Result.RightChop(5).TrimStartAndEnd();
        continue;
      }
      const FString Stripped = StripEnvironmentNamePrefix(Result);
      if (!Stripped.Equals(Result, ESearchCase::CaseSensitive)) {
        Result = Stripped.TrimStartAndEnd();
        continue;
      }
      break;
    }
    return Result;
  };
  const FString SafeFolderStem =
      MakeSafeObjectName(StripObjectPrefix(FolderStem)).TrimStartAndEnd();
  const FString Name = SafeFolderStem.IsEmpty()
                           ? MakeSafeObjectName(StripEnvironmentNamePrefix(AssetName))
                                 .TrimStartAndEnd()
                           : FString();
  FString Stem;
  if (!SafeFolderStem.IsEmpty()) {
    Stem = SafeFolderStem;
  } else if (Profile.bUseAssetIdOnly && !Id.IsEmpty()) {
    Stem = Id;
  } else if (!Id.IsEmpty()) {
    Stem = Name.IsEmpty() ? Id
                          : FString::Printf(TEXT("%s_%s"), *Name, *Id);
  } else {
    Stem = Name.IsEmpty() ? FString(TEXT("AssetHiveAsset")) : Name;
  }
  // 名字被剥成空时（资产名恰好就是 "Env_"）退化为只用 ID，避免出现 "Env__<ID>"。
  if (Stem.IsEmpty()) {
    Stem = Id.IsEmpty() ? FString(TEXT("AssetHiveAsset")) : Id;
  }
  if (Profile.bTemp && !Stem.EndsWith(TEXT("_Temp"), ESearchCase::IgnoreCase)) {
    Stem += TEXT("_Temp");
  }
  return Profile.TypePrefix.IsEmpty()
             ? FString::Printf(TEXT("Env_%s"), *Stem)
             : FString::Printf(TEXT("Env_%s_%s"), *Profile.TypePrefix, *Stem);
}

// 只在重导时匹配旧版的 Prop / Dest 缩写和 Temp 前缀。
static FString LegacyEnvironmentStem(FEnvironmentAssetProfile Profile,
                                     const FString &Name, const FString &Id,
                                     const FString &Folder) {
  if (Profile.TypePrefix == TEXT("Props")) Profile.TypePrefix = TEXT("Prop");
  if (Profile.TypePrefix == TEXT("Destructible")) Profile.TypePrefix = TEXT("Dest");
  if (Profile.bTemp) {
    Profile.TypePrefix = Profile.TypePrefix.IsEmpty() ? FString(TEXT("Temp"))
                                                      : TEXT("Temp_") + Profile.TypePrefix;
    Profile.bTemp = false;
  }
  return BuildEnvironmentObjectStem(Profile, Name, Id, Folder);
}

// 仅在指定资产的直接目录查找已有包，不递归扫描项目。
static bool HasEnvironmentExport(const FString &Folder, const FString &Stem) {
  FString Disk;
  if (!FPackageName::TryConvertLongPackageNameToFilename(Folder, Disk)) return false;
  for (const TCHAR *Sub : {TEXT("Mesh"), TEXT("Meshes"), TEXT("Material"), TEXT("MI"), TEXT("Tex"), TEXT("")}) {
    TArray<FString> Files;
    IFileManager::Get().FindFiles(Files, *(Disk / Sub / TEXT("*.uasset")), true, false);
    for (const FString &File : Files) {
      if (Stem.IsEmpty()) return true;
      for (const TCHAR *Prefix : {TEXT("SM_"), TEXT("MI_"), TEXT("T_")}) {
        const FString Base = Prefix + Stem;
        if (File.StartsWith(Base + TEXT("_")) || File.Equals(Base + TEXT(".uasset"), ESearchCase::IgnoreCase)) return true;
      }
    }
  }
  return false;
}

// Both plant branches use standard tags first. Do not infer a subtype from free-text search tags.
static FPlantAssetProfile ResolveJobPlantProfile(const TArray<FString>& Tags, const FString& Category,
                                                const FString& WindMode) {
  TArray<FString> ProfileTags = Tags;
  if (HasMicroPlantTag({Category})) ProfileTags.AddUnique(TEXT("Micro"));
  const FString WindSubtype = ThirdPartyWindSubtype(WindMode);
  if (Category.TrimStartAndEnd().IsEmpty() && !WindSubtype.IsEmpty() &&
      !HasAssetTag(Tags, TEXT("Tree")) && !HasAssetTag(Tags, TEXT("HeroFoliage")) &&
      !HasAssetTag(Tags, TEXT("Bush")) && !HasAssetTag(Tags, TEXT("Shrub")) &&
      !HasAssetTag(Tags, TEXT("Grass"))) {
    ProfileTags.Add(WindSubtype);
  }
  return ResolvePlantAssetProfile(ProfileTags, Category);
}

static FString ResolveNaniteFoliageFolder(const TSharedPtr<FJsonObject>& Asset, const FString& Root,
                                           FString& Error) {
  Error.Reset();
  FString Name, Category, Subfolder, Source;
  Asset->TryGetStringField(TEXT("assetFolderName"), Name);
  Asset->TryGetStringField(TEXT("plantCategory"), Category);
  Asset->TryGetStringField(TEXT("zionSubfolder"), Subfolder);
  Asset->TryGetStringField(TEXT("source"), Source);
  Name = MakeSafeObjectName(Name.TrimStartAndEnd());
  if (Name.IsEmpty() || Name.Contains(TEXT("/")) || Name.Contains(TEXT("\\"))) {
    Error = TEXT("Nanite Foliage 缺少有效的资产目录名");
    return FString();
  }
  TArray<FString> Tags, ProfileTags, Standard;
  CollectAssetTags(Asset, Tags);
  CollectEnvironmentProfileTags(Asset, Tags, ProfileTags);
  Asset->TryGetStringArrayField(TEXT("standardAssetTags"), Standard);
  const auto Profile = ResolveJobPlantProfile(ProfileTags, Category, ThirdPartyWindMode(Asset));
  if (Profile.SubtypeFolder == TEXT("Micro") || HasAssetTag(Tags, TEXT("Temp"))) {
    Error = TEXT("微观植被和临时资产请使用静态网格分支导出");
    return FString();
  }
  const bool bZion = HasZionTaggedAsset(Asset);
  Tags.Add(Source);
  const FString SafeSub = SanitizeZionSubfolder(Subfolder);
  FString Folder = ResolveThirdPartyCategoryFolder(Root / Profile.SubtypeFolder, IsThirdPartyAsset(Tags), bZion, false);
  if (bZion && !SafeSub.IsEmpty()) Folder /= SafeSub;
  Folder /= Name;

  // Earlier jobs used only the standard tags and omitted ThirdParty. Prefer an existing NF export.
  const FString Legacy = Root / ResolvePlantAssetProfile(Standard).SubtypeFolder / SafeSub / Name;
  if (Legacy != Folder && !HasEnvironmentExport(Folder / TEXT("NaniteFoliage"), FString()) &&
      HasEnvironmentExport(Legacy / TEXT("NaniteFoliage"), FString())) {
    return Legacy;
  }
  return Folder;
}

static FString BuildEnvironmentAssetMaterialName(
    const FString &EnvironmentStem, int32 GroupId,
    bool bMultipleTextureGroups, const FString &VariantKey) {
  const FString GroupSegment =
      bMultipleTextureGroups
          ? FString::Printf(TEXT("_%03d"), GroupId)
          : FString();
  return FString::Printf(TEXT("MI_%s%s_%s"), *EnvironmentStem,
                         *GroupSegment, *VariantKey);
}


static FString ToSlotSuffix(const FString &SlotName);

static FString To3DTextureSlotSuffix(const FString &SlotName) {
  if (SlotName == TEXT("albedo")) return TEXT("AL");
  if (SlotName == TEXT("normal")) return TEXT("N");
  if (SlotName == TEXT("orm")) return TEXT("ORM");
  if (SlotName == TEXT("mask")) return TEXT("Mask");
  if (SlotName == TEXT("uv2ao")) return TEXT("UV2AO");
  if (SlotName == TEXT("opacity")) return TEXT("O");
  if (SlotName == TEXT("emissive")) return TEXT("E");
  if (SlotName == TEXT("metalness")) return TEXT("M");
  if (SlotName == TEXT("roughness")) return TEXT("R");
  if (SlotName == TEXT("displacement")) return TEXT("Dis");
  if (SlotName == TEXT("subsurfacecolor")) return TEXT("SSC");
  if (SlotName == TEXT("translucency")) return TEXT("T");
  if (SlotName == TEXT("fuzz")) return TEXT("Fuzz");
  return ToSlotSuffix(SlotName).ToUpper();
}

static int32 EnvironmentTextureLimit(const FEnvironmentAssetProfile &Profile, const FString &Slot) {
  if (Slot == TEXT("albedo") || Slot == TEXT("normal"))
    return !Profile.bTemp && Profile.bHighResPreset ? 4096 : 2048;
  return Profile.bHighResPreset ? 2048 : 1024;
}

// Keep a previously published package, including an older name without a size segment.
static FString ZionTextureName(const FString& Folder, const FString& Original,
                               const FString& Slot, const FEnvironmentAssetProfile& Profile,
                               const FString& Requested, const FString& File = FString()) {
  int32 Split;
  if (!Original.FindLastChar(TEXT('_'), Split) || !Original.StartsWith(TEXT("T_Env_")) ||
      FPackageName::DoesPackageExist(Folder / Original)) return Original;
  const FString Stem = Original.Left(Split);
  if (Stem.EndsWith(TEXT("_1K")) || Stem.EndsWith(TEXT("_2K")) || Stem.EndsWith(TEXT("_4K"))) return Original;
  const FString Suffix = Slot == TEXT("albedo") ? TEXT("_D") : Original.Mid(Split);
  if (Suffix != Original.Mid(Split) && FPackageName::DoesPackageExist(Folder / (Stem + Suffix)))
    return Stem + Suffix;
  int32 Size = Requested == TEXT("4K") ? 4096 : Requested == TEXT("1K") ? 1024 : 2048;
  // Desktop output is TGA. A 4K request may still be backed by a smaller original.
  if (FPaths::GetExtension(File).Equals(TEXT("tga"), ESearchCase::IgnoreCase)) {
    TUniquePtr<FArchive> Reader(IFileManager::Get().CreateFileReader(*File, FILEREAD_Silent));
    if (Reader && Reader->TotalSize() >= 18) {
      uint8 Header[18] = {};
      Reader->Serialize(Header, sizeof(Header));
      const int32 Edge = FMath::Max(Header[12] | (Header[13] << 8), Header[14] | (Header[15] << 8));
      if (Edge > 0 && !Reader->IsError()) Size = Edge;
    }
  }
  Size = FMath::Min(Size, EnvironmentTextureLimit(Profile, Slot));
  const FString Preferred = Stem + (Size > 2048 ? TEXT("_4K") : Size > 1024 ? TEXT("_2K") : TEXT("_1K")) + Suffix;
  if (FPackageName::DoesPackageExist(Folder / Preferred)) return Preferred;
  for (const TCHAR* Tier : {TEXT("_1K"), TEXT("_2K"), TEXT("_4K")}) {
    const FString Existing = Stem + Tier + Suffix;
    if (Existing != Preferred && FPackageName::DoesPackageExist(Folder / Existing)) return Existing;
  }
  return Preferred;
}

static void Apply3DAssetTexturePreset(UTexture *Texture,
                                      const FString &SlotName,
                                      const FEnvironmentAssetProfile &Profile,
                                      bool bUseVT) {
  if (!Texture) {
    return;
  }
  const UTexture2D *Texture2D = Cast<UTexture2D>(Texture);
  const int32 ActualMax = Texture2D
                              ? FMath::Max(Texture2D->GetSizeX(), Texture2D->GetSizeY())
                              : 0;
  int32 DesiredLimit = EnvironmentTextureLimit(Profile, SlotName);
  if (ActualMax > 0) {
    DesiredLimit = FMath::Min(DesiredLimit, ActualMax);
  }
  Texture->MaxTextureSize = FMath::Clamp(DesiredLimit, 256, 8192);
  Texture->MipGenSettings = TMGS_FromTextureGroup;
  // 1024 的 ORM 等纹理也使用 VT，保证与同组的 VT 材质采样一致。
  Texture->VirtualTextureStreaming = Profile.bMask || (bUseVT && Texture->MaxTextureSize >= 1024);

  if (SlotName == TEXT("albedo")) {
    Texture->CompressionSettings = TC_Default;
    Texture->SRGB = true;
    Texture->CompressionNoAlpha = true;
    Texture->LODGroup = TEXTUREGROUP_World;
    Texture->LossyCompressionAmount = TLCA_Low;
  } else if (SlotName == TEXT("normal")) {
    Texture->CompressionSettings = TC_Normalmap;
    Texture->SRGB = false;
    Texture->CompressionNoAlpha = true;
    Texture->LODGroup = TEXTUREGROUP_WorldNormalMap;
    Texture->LossyCompressionAmount = TLCA_Low;
  } else if (SlotName == TEXT("emissive") ||
             SlotName == TEXT("subsurfacecolor") ||
             SlotName == TEXT("translucency")) {
    Texture->CompressionSettings = TC_Default;
    Texture->SRGB = true;
    Texture->CompressionNoAlpha = true;
    Texture->LODGroup = TEXTUREGROUP_World;
    Texture->LossyCompressionAmount = TLCA_Medium;
  } else if (SlotName == TEXT("orm")) {
    Texture->CompressionSettings = TC_Masks;
    Texture->SRGB = false;
    Texture->CompressionNoAlpha = true;
    Texture->LODGroup = TEXTUREGROUP_World;
    Texture->LossyCompressionAmount = TLCA_Medium;
  } else if (SlotName == TEXT("mask") || SlotName == TEXT("opacity")) {
    Texture->CompressionSettings = TC_Masks;
    Texture->SRGB = false;
    Texture->CompressionNoAlpha = false;
    Texture->LODGroup = TEXTUREGROUP_World;
    Texture->LossyCompressionAmount = TLCA_Medium;
  } else if (SlotName == TEXT("fuzz") || SlotName == TEXT("metalness") ||
             SlotName == TEXT("roughness") || SlotName == TEXT("ao") || SlotName == TEXT("uv2ao") ||
             SlotName == TEXT("displacement")) {
    Texture->CompressionSettings = TC_Masks;
    Texture->SRGB = false;
    Texture->CompressionNoAlpha = true;
    Texture->LODGroup = TEXTUREGROUP_World;
    Texture->LossyCompressionAmount = TLCA_Medium;
  }
}

// Megascans and PBRMAX 3D assets arrive as dense scan meshes. Instead of
// decimating the source mesh the Nanite build keeps only a fraction of the
// source triangles so the asset stays inside the scene Dressing mesh spec:
// 300k triangles, or 550k once the asset is bigger than 10 m on any axis.
static float GetSourceMeshMaxDimensionCm(const FMeshDescription &Mesh) {
  const FBox Bounds = Mesh.ComputeBoundingBox();
  const FVector Size = Bounds.GetSize();
  return static_cast<float>(FMath::Max3(Size.X, Size.Y, Size.Z));
}

// 陈设只有三个维度都大于阈值才按大件处理。
static int32 ResolveScanSourceTriangleBudget(const FVector &SizeCm) {
  return SizeCm.GetMin() > UAssetHiveSettings::GetAsset3DLargeSizeThresholdCm()
             ? UAssetHiveSettings::GetAsset3DLargeMaxLOD0Triangles()
             : UAssetHiveSettings::GetAsset3DMaxLOD0Triangles();
}

// Returns true when the Nanite keep percentage was written for this mesh.
// BudgetOverride > 0 时直接使用该预算（Props 固定 15 万面，与尺寸无关）。
static bool ApplyNaniteTriangleBudget(UStaticMesh *StaticMesh,
                                      FString &OutSummary,
                                      int32 BudgetOverride = 0) {
  OutSummary.Reset();
  if (!StaticMesh) {
    return false;
  }
  const FMeshDescription *SourceMesh = StaticMesh->GetMeshDescription(0);
  if (!SourceMesh) {
    return false;
  }
  const int32 SourceTriangles = SourceMesh->Triangles().Num();
  if (SourceTriangles <= 0) {
    return false;
  }
  const FVector SizeCm = SourceMesh->ComputeBoundingBox().GetSize();
  const float MaxDimensionCm = static_cast<float>(SizeCm.GetMax());
  const int32 TriangleBudget = BudgetOverride > 0
                                   ? BudgetOverride
                                   : ResolveScanSourceTriangleBudget(SizeCm);
  if (TriangleBudget <= 0) {
    return false;
  }
  // Keeping 100% of the source triangles leaves Nanite untouched.
  const float KeepPercent =
      SourceTriangles <= TriangleBudget
          ? 1.0f
          : FMath::Clamp(static_cast<float>(TriangleBudget) /
                             static_cast<float>(SourceTriangles),
                         0.0f, 1.0f);
  if (FMath::IsNearlyEqual(GetMutableNaniteSettings(StaticMesh)->KeepPercentTriangles,
                           KeepPercent, 0.0001f)) {
    return false;
  }
  GetMutableNaniteSettings(StaticMesh)->KeepPercentTriangles = KeepPercent;
  OutSummary = FString::Printf(
      TEXT("%s %.2f m source, %d triangles, budget %d, Nanite keep %.4f"),
      *StaticMesh->GetName(), MaxDimensionCm / 100.0f, SourceTriangles,
      TriangleBudget, KeepPercent);
  UE_LOG(LogTemp, Display, TEXT("AssetHive import: %s"), *OutSummary);
  return true;
}

// Dressing 绝对兜底（2026-10-29）：无论第一轮档位减面（分类固定档 / Dressing 档）
// 的结果如何，网格阶段都要再走一遍 Dressing 上限检查 —— 单边 ≥5m 55 万、否则 30 万。
// 只降不升：已经在预算内的资产（例如 Props 15 万、Kits 10 万）保持原 keep，不会被抬高。
static bool ClampNaniteDressingBudget(UStaticMesh *StaticMesh,
                                      FString &OutSummary) {
  OutSummary.Reset();
  if (!StaticMesh) {
    return false;
  }
  const FMeshDescription *SourceMesh = StaticMesh->GetMeshDescription(0);
  if (!SourceMesh) {
    return false;
  }
  const int32 SourceTriangles = SourceMesh->Triangles().Num();
  if (SourceTriangles <= 0) {
    return false;
  }
  const FVector SizeCm = SourceMesh->ComputeBoundingBox().GetSize();
  const float MaxDimensionCm = static_cast<float>(SizeCm.GetMax());
  const int32 TriangleBudget = ResolveScanSourceTriangleBudget(SizeCm);
  if (TriangleBudget <= 0) {
    return false;
  }
  // 该上限允许的最大 keep：源面数本身在预算内时为 1.0。
  const float MaxKeep =
      SourceTriangles <= TriangleBudget
          ? 1.0f
          : FMath::Clamp(static_cast<float>(TriangleBudget) /
                             static_cast<float>(SourceTriangles),
                         0.0f, 1.0f);
  FMeshNaniteSettings *NaniteSettings = GetMutableNaniteSettings(StaticMesh);
  const float CurrentKeep = NaniteSettings->KeepPercentTriangles;
  if (CurrentKeep <= MaxKeep + 0.0001f) {
    return false;  // 已经是更严的档位（或恰好达标），不做任何修改
  }
  NaniteSettings->KeepPercentTriangles = MaxKeep;
  OutSummary = FString::Printf(
      TEXT("%s %.2f m Dressing 兜底: %d triangles, budget %d, keep %.4f -> %.4f"),
      *StaticMesh->GetName(), MaxDimensionCm / 100.0f, SourceTriangles,
      TriangleBudget, CurrentKeep, MaxKeep);
  UE_LOG(LogTemp, Display, TEXT("AssetHive import: %s"), *OutSummary);
  return true;
}

// 3D Plants 面数规范（md §5.2）：Tree 100k / Bush 35k / Grass 10k /
// HeroFoliage 200k / Micro 10k。超出时用 Nanite 保留百分比压到规范内。
static bool ApplyPlantNaniteTriangleBudget(UStaticMesh *StaticMesh,
                                           int32 TriangleBudget,
                                           FString &OutSummary) {
  OutSummary.Reset();
  if (!StaticMesh || TriangleBudget <= 0) {
    return false;
  }
  const FMeshDescription *SourceMesh = StaticMesh->GetMeshDescription(0);
  if (!SourceMesh) {
    return false;
  }
  const int32 SourceTriangles = SourceMesh->Triangles().Num();
  if (SourceTriangles <= 0) {
    return false;
  }
  const float MaxDimensionCm = GetSourceMeshMaxDimensionCm(*SourceMesh);
  const float KeepPercent =
      SourceTriangles <= TriangleBudget
          ? 1.0f
          : FMath::Clamp(static_cast<float>(TriangleBudget) /
                             static_cast<float>(SourceTriangles),
                         0.0f, 1.0f);
  if (FMath::IsNearlyEqual(GetMutableNaniteSettings(StaticMesh)->KeepPercentTriangles,
                           KeepPercent, 0.0001f)) {
    return false;
  }
  GetMutableNaniteSettings(StaticMesh)->KeepPercentTriangles = KeepPercent;
  OutSummary = FString::Printf(
      TEXT("%s %.2f m plant source, %d triangles, plant budget %d, Nanite keep %.4f"),
      *StaticMesh->GetName(), MaxDimensionCm / 100.0f, SourceTriangles,
      TriangleBudget, KeepPercent);
  UE_LOG(LogTemp, Display, TEXT("AssetHive import: %s"), *OutSummary);
  return true;
}

// 普通植被的裁切预算只能收紧静态网格上限。NF 骨骼网格走独立的导入流程。
static int32 ResolveOpaquePlantTriangleBudget(const FPlantAssetProfile &Profile, int32 Requested = 0) {
  if (Requested <= 0) return Profile.MaxLOD0Triangles;
  return Profile.MaxLOD0Triangles > 0 ? FMath::Min(Requested, Profile.MaxLOD0Triangles) : Requested;
}

static bool FbxHasSmoothingGroupLayer(const FString &SourceFile) {
  TArray<uint8> FileData;
  if (!FFileHelper::LoadFileToArray(FileData, *SourceFile)) {
    UE_LOG(LogTemp, Warning,
           TEXT("AssetHive import: failed to read FBX smoothing data: %s"),
           *SourceFile);
    // Keep the imported data untouched when the source cannot be inspected.
    return true;
  }

  static constexpr ANSICHAR SmoothingToken[] = "LayerElementSmoothing";
  constexpr int32 SmoothingTokenLength = UE_ARRAY_COUNT(SmoothingToken) - 1;
  if (FileData.Num() < SmoothingTokenLength) {
    return false;
  }

  const uint8 *Data = FileData.GetData();
  const uint8 FirstTokenByte = static_cast<uint8>(SmoothingToken[0]);
  for (int32 Offset = 0; Offset <= FileData.Num() - SmoothingTokenLength;
       ++Offset) {
    if (Data[Offset] == FirstTokenByte &&
        FMemory::Memcmp(Data + Offset, SmoothingToken,
                        SmoothingTokenLength) == 0) {
      return true;
    }
  }
  return false;
}

// UE keeps Recompute Normals disabled for this import path. When an FBX has
// no smoothing-group layer, derive explicit hard edges from the polygon angle
// while leaving the imported vertex normals untouched.
static bool ApplyGeneratedSmoothingGroups(UStaticMesh *StaticMesh,
                                          float AngleDegrees,
                                          FString &OutSummary) {
  OutSummary.Reset();
  if (!StaticMesh) {
    return false;
  }

  const float ClampedAngle = FMath::Clamp(AngleDegrees, 0.0f, 180.0f);
  const float CosThreshold =
      FMath::Cos(FMath::DegreesToRadians(ClampedAngle));
  int32 GeneratedLodCount = 0;
  int32 GeneratedHardEdgeCount = 0;

  for (int32 LodIndex = 0; LodIndex < StaticMesh->GetNumSourceModels();
       ++LodIndex) {
    FMeshDescription *Mesh = StaticMesh->GetMeshDescription(LodIndex);
    if (!Mesh || Mesh->Polygons().Num() == 0 || Mesh->Triangles().Num() == 0) {
      continue;
    }

    FStaticMeshAttributes Attributes(*Mesh);
    Attributes.Register(true);
    FStaticMeshOperations::ComputeTriangleTangentsAndNormals(*Mesh);
    Mesh->BuildEdgeIndexers();
    Mesh->BuildPolygonIndexers();

    TTriangleAttributesRef<FVector3f> TriangleNormals =
        Attributes.GetTriangleNormals();
    TMap<FPolygonID, FVector3f> PolygonNormals;
    PolygonNormals.Reserve(Mesh->Polygons().Num());
    for (const FPolygonID PolygonID : Mesh->Polygons().GetElementIDs()) {
      FVector3f NormalSum = FVector3f::ZeroVector;
      int32 TriangleCount = 0;
      for (const FTriangleID TriangleID :
           Mesh->GetPolygonTriangles(PolygonID)) {
        NormalSum += TriangleNormals[TriangleID];
        ++TriangleCount;
      }
      PolygonNormals.Add(PolygonID, TriangleCount > 0
                                        ? NormalSum.GetSafeNormal()
                                        : FVector3f::ZeroVector);
    }

    TEdgeAttributesRef<bool> EdgeHardnesses = Attributes.GetEdgeHardnesses();
    int32 HardEdgeCount = 0;
    for (const FEdgeID EdgeID : Mesh->Edges().GetElementIDs()) {
      const TArray<FPolygonID, TInlineAllocator<2>> ConnectedPolygons =
          Mesh->GetEdgeConnectedPolygons<TInlineAllocator<2>>(EdgeID);
      bool bHardEdge = ConnectedPolygons.Num() != 2;
      if (!bHardEdge) {
        const FVector3f *FirstNormal =
            PolygonNormals.Find(ConnectedPolygons[0]);
        const FVector3f *SecondNormal =
            PolygonNormals.Find(ConnectedPolygons[1]);
        bHardEdge =
            !FirstNormal || !SecondNormal ||
            FVector3f::DotProduct(*FirstNormal, *SecondNormal) < CosThreshold;
      }
      EdgeHardnesses[EdgeID] = bHardEdge;
      HardEdgeCount += bHardEdge ? 1 : 0;
    }

    StaticMesh->GetSourceModel(LodIndex)
        .BuildSettings.bRecomputeNormals = false;
    StaticMesh->CommitMeshDescription(LodIndex);
    ++GeneratedLodCount;
    GeneratedHardEdgeCount += HardEdgeCount;
  }

  if (GeneratedLodCount == 0) {
    return false;
  }

  OutSummary = FString::Printf(
      TEXT("%s: generated smoothing groups for %d LOD(s), %d hard edge(s), angle %.1f deg; Recompute Normals remains disabled"),
      *StaticMesh->GetName(), GeneratedLodCount, GeneratedHardEdgeCount,
      ClampedAngle);
  UE_LOG(LogTemp, Display, TEXT("AssetHive import: %s"), *OutSummary);
  return true;
}

// 合成风的片参数：按连通片（叶片/枝条卡片）推导锚点/方向/最大投影。
// 连通片 = 共享顶点并查集 + 位置焊接：不透明裁切等管线导出的 FBX 会把同一位置的顶点逐角拆开
//   （顶点数 = 角数，每个三角形各自持有 3 个独立顶点），只按共享顶点判定会把每个三角形当成一片，
//   各片的锚点/方向/权重都不同，片与片之间即出现 WPO 顶点撕裂。因此连通片判定前先按位置合并重复顶点。
//   焊接只参与连通性判定，不修改网格本身；正常的卡片式 FBX（顶点已共享）不受影响。
// 每片：锚点 = 片内最低 25% 顶点质心，方向 = 底 25% → 顶 25% 质心的方向，
//   最大投影 = 片内顶点沿方向相对锚点的投影最大值（权重归一化到 0..1 的分母）。
struct FPlantWindIslandParameters {
  TArray<int32> IslandOfVertex;
  TArray<FVector3f> BasePosition;
  // 顶部 25% 质心：SpeedTree 的 UV1.x（PackedPosition）编码的是叶片顶端位置。
  TArray<FVector3f> TipPosition;
  TArray<FVector3f> Direction;
  TArray<float> MaxProjection;
  FVector3f MeshMin = FVector3f(TNumericLimits<float>::Max());
  FVector3f MeshMax = FVector3f(-TNumericLimits<float>::Max());
  int32 IslandsBeforeWeld = 0;
  int32 WeldMergedVertices = 0;

  int32 Num() const { return BasePosition.Num(); }
};

static FIntVector PlantLayerSourceVertexCell(const FVector3f& P) {
  const auto Q=[](float V) { return int32(FMath::RoundHalfToEven(double(V)*10000.)); };
  return FIntVector(Q(P.X),Q(P.Y),Q(P.Z));
}

static bool PlantLayerSourceTriangleHasSurface(const FVector3f& A,const FVector3f& B,const FVector3f& C) {
  const auto One=PlantLayerSourceVertexCell(A), Two=PlantLayerSourceVertexCell(B), Three=PlantLayerSourceVertexCell(C);
  return One!=Two && Two!=Three && Three!=One;
}

static bool ComputePlantWindIslands(FMeshDescription &Mesh,
                                    FPlantWindIslandParameters &Out, bool bLayerSource = false,
                                    float LayerPrecisionWeldEpsilon = 0.f) {
  Out = FPlantWindIslandParameters();
  const int32 VertexCount = Mesh.Vertices().Num();
  if (VertexCount == 0 || Mesh.Triangles().Num() == 0) {
    return false;
  }
  FStaticMeshAttributes Attributes(Mesh);
  Attributes.Register(true);
  TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();

  // 连通片：共享顶点即同片（并查集 + 路径压缩）。
  TArray<int32> Parents;
  Parents.SetNumUninitialized(VertexCount);
  for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
    Parents[VertexIndex] = VertexIndex;
  }
  auto FindRoot = [&Parents](int32 Index) {
    while (Parents[Index] != Index) {
      Parents[Index] = Parents[Parents[Index]];
      Index = Parents[Index];
    }
    return Index;
  };
  for (const FTriangleID TriangleID : Mesh.Triangles().GetElementIDs()) {
    const TArrayView<const FVertexID> Corners = Mesh.GetTriangleVertices(TriangleID);
    if (Corners.Num() < 3) {
      continue;
    }
    if (bLayerSource && !PlantLayerSourceTriangleHasSurface(Positions[Corners[0]],Positions[Corners[1]],Positions[Corners[2]])) {
      continue;
    }
    const int32 First = Corners[0].GetValue();
    for (int32 Corner = 1; Corner < 3; ++Corner) {
      const int32 RootA = FindRoot(First);
      const int32 RootB = FindRoot(Corners[Corner].GetValue());
      if (RootA != RootB) {
        Parents[RootB] = RootA;
      }
    }
  }

  // 焊接前的连通片数量：仅用于诊断逐角拆分的源网格（正常网格前后一致）。
  {
    TSet<int32> RootsBeforeWeld;
    RootsBeforeWeld.Reserve(VertexCount);
    for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
      RootsBeforeWeld.Add(FindRoot(VertexIndex));
    }
    Out.IslandsBeforeWeld = RootsBeforeWeld.Num();
  }

  // 位置焊接：把逐角拆开的重复顶点合并回同一片，避免每三角形各成一片产生 WPO 撕裂。
  const FBox MeshBounds = Mesh.ComputeBoundingBox();
  const float WeldEpsilon = FMath::Max(
      static_cast<float>(MeshBounds.GetSize().Size()) * 1e-5f, 1e-3f);
  if (bLayerSource) {
    // Match the detector's 0.0001 cm integer XYZ cells. The ordinary contour
    // weld radius scales with plant size and can join separate nearby leaves.
    TMap<FIntVector,int32> FirstAt;
    FirstAt.Reserve(VertexCount);
    for (int32 I=0; I<VertexCount; ++I) {
      const FVector3f P=Positions[FVertexID(I)];
      const FIntVector Cell=PlantLayerSourceVertexCell(P);
      if (const int32* First=FirstAt.Find(Cell)) {
        Parents[FindRoot(I)]=FindRoot(*First);
        ++Out.WeldMergedVertices;
      } else FirstAt.Add(Cell,I);
    }
    // FBX 双精度坐标转为 FVector3f 后可能跨过量化格边界；仅按显式微米容差补焊。
    if (LayerPrecisionWeldEpsilon > 0.f) {
      Out.WeldMergedVertices += AssetHivePlantWind::WeldCoincidentVertices(
          VertexCount, [&Positions](int32 I) { return Positions[FVertexID(I)]; }, Parents,
          LayerPrecisionWeldEpsilon);
    }
  } else {
    Out.WeldMergedVertices = AssetHivePlantWind::WeldCoincidentVertices(
        VertexCount, [&Positions](int32 I) { return Positions[FVertexID(I)]; }, Parents, WeldEpsilon);
  }

  struct FIslandAccumulator {
    int32 Count = 0;
    float MinZ = TNumericLimits<float>::Max();
    float MaxZ = -TNumericLimits<float>::Max();
    FVector3f Min = FVector3f(TNumericLimits<float>::Max());
    FVector3f Max = FVector3f(-TNumericLimits<float>::Max());
    FVector3d Sum = FVector3d::ZeroVector;
    FVector3d LowSum = FVector3d::ZeroVector;
    int32 LowCount = 0;
    FVector3d HighSum = FVector3d::ZeroVector;
    int32 HighCount = 0;
  };

  Out.IslandOfVertex.SetNumUninitialized(VertexCount);
  TArray<int32> IslandIndexByRoot;
  IslandIndexByRoot.Init(INDEX_NONE, VertexCount);
  TArray<FIslandAccumulator> Accumulators;
  for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
    const FVector3f Position = Positions[FVertexID(VertexIndex)];
    const int32 Root = FindRoot(VertexIndex);
    int32 IslandIndex = IslandIndexByRoot[Root];
    if (IslandIndex == INDEX_NONE) {
      IslandIndex = Accumulators.AddDefaulted();
      IslandIndexByRoot[Root] = IslandIndex;
    }
    Out.IslandOfVertex[VertexIndex] = IslandIndex;
    FIslandAccumulator &Accumulator = Accumulators[IslandIndex];
    Accumulator.Count += 1;
    Accumulator.MinZ = FMath::Min(Accumulator.MinZ, Position.Z);
    Accumulator.MaxZ = FMath::Max(Accumulator.MaxZ, Position.Z);
    for (int32 Axis = 0; Axis < 3; ++Axis) {
      Accumulator.Min[Axis] = FMath::Min(Accumulator.Min[Axis], Position[Axis]);
      Accumulator.Max[Axis] = FMath::Max(Accumulator.Max[Axis], Position[Axis]);
      Out.MeshMin[Axis] = FMath::Min(Out.MeshMin[Axis], Position[Axis]);
      Out.MeshMax[Axis] = FMath::Max(Out.MeshMax[Axis], Position[Axis]);
    }
    Accumulator.Sum += FVector3d(Position);
  }
  // 底/顶 25%（按片内 Z 范围）质心。
  for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
    FIslandAccumulator &Accumulator =
        Accumulators[Out.IslandOfVertex[VertexIndex]];
    const float HeightRange = Accumulator.MaxZ - Accumulator.MinZ;
    const FVector3f Position = Positions[FVertexID(VertexIndex)];
    if (Position.Z <= Accumulator.MinZ + HeightRange * 0.25f) {
      Accumulator.LowSum += FVector3d(Position);
      Accumulator.LowCount += 1;
    }
    if (Position.Z >= Accumulator.MaxZ - HeightRange * 0.25f) {
      Accumulator.HighSum += FVector3d(Position);
      Accumulator.HighCount += 1;
    }
  }

  const int32 IslandCount = Accumulators.Num();
  Out.BasePosition.SetNum(IslandCount);
  Out.TipPosition.SetNum(IslandCount);
  Out.Direction.SetNum(IslandCount);
  Out.MaxProjection.Init(0.0f, IslandCount);
  for (int32 IslandIndex = 0; IslandIndex < IslandCount; ++IslandIndex) {
    const FIslandAccumulator &Accumulator = Accumulators[IslandIndex];
    const FVector3d Center = Accumulator.Count > 0
                                 ? Accumulator.Sum / Accumulator.Count
                                 : FVector3d::ZeroVector;
    FVector3f Base = FVector3f(Center);
    FVector3f Tip = FVector3f(Center);
    if (Accumulator.LowCount > 0) {
      Base = FVector3f(Accumulator.LowSum / Accumulator.LowCount);
    }
    if (Accumulator.HighCount > 0) {
      Tip = FVector3f(Accumulator.HighSum / Accumulator.HighCount);
    }
    const float HeightRange = Accumulator.MaxZ - Accumulator.MinZ;
    const FVector3f Delta = Tip - Base;
    const float MinDirectionLength =
        FMath::Max(HeightRange * 0.05f, KINDA_SMALL_NUMBER);
    if (Delta.SizeSquared() > MinDirectionLength * MinDirectionLength) {
      Out.Direction[IslandIndex] = Delta.GetSafeNormal();
    } else {
      // 退化片（例如水平卡片）：取该片最长轴作为方向。
      const FVector3f Extent = Accumulator.Max - Accumulator.Min;
      int32 Axis = 0;
      if (Extent.Y > Extent.X) {
        Axis = 1;
      }
      if (Extent.Z > Extent[Axis]) {
        Axis = 2;
      }
      FVector3f Fallback = FVector3f::ZeroVector;
      Fallback[Axis] = 1.0f;
      Out.Direction[IslandIndex] = Fallback;
    }
    Out.BasePosition[IslandIndex] = Base;
    // SpeedTree UV1.x 实测：ThickGrass* / Grass3 三个资产的平均误差，顶部质心 8~12cm
    // （≈一个量化格距），基部质心 36~51cm。因此 UV1.x 用顶部位置而非基部。
    Out.TipPosition[IslandIndex] = Tip;
  }

  // 每片沿方向的最大投影，用于把权重归一化到 0..1。
  for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
    const int32 IslandIndex = Out.IslandOfVertex[VertexIndex];
    const float Projection = FVector3f::DotProduct(
        Positions[FVertexID(VertexIndex)] - Out.BasePosition[IslandIndex],
        Out.Direction[IslandIndex]);
    Out.MaxProjection[IslandIndex] =
        FMath::Max(Out.MaxProjection[IslandIndex], Projection);
  }
  return IslandCount > 0;
}

// 原始量化口径优先；仅在浮点拆岛且补焊后精确恢复声明数量时采用微米容差。
static bool ComputePlantLayerSourceIslands(FMeshDescription& Mesh, int32 Expected,
    FPlantWindIslandParameters& Out, float& UsedEpsilon) {
  UsedEpsilon=0.f;
  if (!ComputePlantWindIslands(Mesh,Out,true)) return false;
  if (Expected<=0 || Out.Num()<=Expected) return true;
  for (const float Epsilon : {1e-4f,2e-4f}) {
    FPlantWindIslandParameters Candidate;
    if (!ComputePlantWindIslands(Mesh,Candidate,true,Epsilon)) return false;
    if (Candidate.Num()==Expected) {
      Out=MoveTemp(Candidate); UsedEpsilon=Epsilon; return true;
    }
    if (Candidate.Num()<Expected) break;
  }
  // 数量不符时保留原结果，让完整绑定校验给出错误，不能强行合并到目标数量。
  return true;
}

// 风单元合并模式（2026-10-07）：
//   None             —— 每个连通片各为一组参数（Bush）。
//   FrondLike        —— 仅把“主轴 + 短子叶”结构的连通簇合并（Grass，v4 判定）。
//   ConnectedCluster —— Fern：每片叶一个风单元（v7）。core 近似重合才合并；小叶卡片
//                       按最近 core + 径向方位归属；同片叶共享锚点/方向/沿轴权重场，
//                       不同叶片独立运动，避免整株合一后的共享运动形变。
enum class EPlantWindFrondMergeMode : uint8 {
  None,
  FrondLike,
  ConnectedCluster,
};

static EPlantWindFrondMergeMode PlantWindMergeMode(EPlantSyntheticWind Style) {
  if (Style == EPlantSyntheticWind::Branch1) return EPlantWindFrondMergeMode::FrondLike;
  // Keep child cards distinct. The separate support pass reconstructs their parent limb or rachis.
  if (HasSyntheticBranch2(Style)) return EPlantWindFrondMergeMode::None;
  return EPlantWindFrondMergeMode::ConnectedCluster;
}

// SpeedTree frond 规则（SpeedTreeCommon.ush：Frond Wind / DirectionalBranchWindFrondStyle /
// LeafTumble）：一个 frond（叶轴 + 附着其上的子叶）共用同一个风力锚点、同一弯曲方向与
// 同一条沿轴权重场；叶片的相位由该锚点决定。合成风据此把空间相接、且呈“主轴 + 短子叶”
// 结构的连通片合并为一个叶片簇（frond），让叶轴与子叶在交界处取到同一套参数，从根上消除
// 分离；长度相近、仅根部相触的独立叶片（草叶簇）不合并，保留各自锚点与相位，动感不变。
struct FPlantWindFrondParameters {
  TArray<int32> FrondOfIsland;
  TArray<FVector3f> BasePosition;
  TArray<FVector3f> TipPosition;
  TArray<FVector3f> Direction;
  TArray<float> MaxProjection;
  int32 ConsolidatedFrondCount = 0;
  float JoinDistance = 0.0f;

  int32 Num() const { return BasePosition.Num(); }
};

// Fern 结构化风推导（F1-F4 + 回退判据）
struct FPlantWindFernStructure {
  TArray<FVector3f> Axis;
  TArray<float> Length;
  TArray<FVector3f> Base;
  TArray<FVector3f> Tip;
  TArray<float> Width;
  TArray<float> Planarity;
  TArray<float> MaxProjection;
  TArray<uint8> Rachis;
  TArray<int32> ClusterOfIsland;
  TArray<FVector3f> ClusterBase;
  TArray<FVector3f> ClusterDirection;
  TArray<FVector3f> ClusterWindPosition;
  TArray<float> ClusterMaxProjection;
  TSet<uint64> StructuralIslandPairs;
  TSet<uint64> StructuralClusterPairs;
  TArray<AssetHivePlantWind::FPlantWindStructuralSeam> StructuralSeams;
  float JoinDistance = 0.0f;
  float ContactDistance = 0.0f;
  float AttachDistance = 0.0f;
  float SpanLimit = 0.0f;
  int32 RachisCount = 0;
  int32 ClusterCount = 0;
  int32 CandidatePairCount = 0;
  int32 MergedPairCount = 0;
  // 邻近合并（贴合且同向的连通片并入同一风单元）统计，见 ComputePlantWindFernStructure 内注释。
  int32 ProximityMerges = 0;
  int32 ProximityRejectedBySpan = 0;
  int32 ProximityRejectedByRachis = 0;
  int32 RejectedBySpan = 0;
  int32 RejectedByRachisCapacity = 0;
  int32 RejectedParallelRachis = 0;
  int32 LargestClusterIslands = 0;
  float LargestClusterShare = 0.0f;
  bool bFallbackPerIsland = false;
};

template <typename TGetPosition>
static bool ComputePlantWindFernStructure(int32 VertexCount,
                                          TGetPosition &&GetPosition,
                                          const FPlantWindIslandParameters &Islands,
                                          FPlantWindFernStructure &Out) {
  Out = FPlantWindFernStructure();
  const int32 IslandCount = Islands.Num();
  if (VertexCount <= 0 || IslandCount <= 0 || Islands.IslandOfVertex.Num() < VertexCount) {
    return false;
  }
  const FVector3f MeshSize = Islands.MeshMax - Islands.MeshMin;
  const float Diagonal = MeshSize.Size();
  if (Diagonal <= KINDA_SMALL_NUMBER) {
    return false;
  }
  // F1 参数：按资产对角自适应（原型终版 0.005 / 0.010 / 0.02，单位 cm）。
  // 跨度上限由 0.5 提到 0.75（2026-10-16，275 资产 /2566 变体实测标定）：
  //   · 库内「单片长度 / 全网对角」中位 0.40~0.65，单张叶片本身就接近 0.5·diag，
  //     0.5 的跨度上限会把「叶片 + 其所属叶轴碎片」这类合法合并挡掉（实测
  //     SM_..._04 一张网里有 48 对合并被跨度拒绝）；
  //   · 离线 A/B（fern-rule6.cjs，跨簇贴合对 = 会动出可见缝隙的接触对）：
  //     该资产真贴合跨簇对 55 → 22、含叶尖者 36 → 11；结构撕裂 52 → 0 的资产亦有；
  //   · 安全性：32 个跨类别样本中最大簇占比上限 60%，未出现整株并簇；
  //     0.75 与 1.5 结果相同（约束已转移到每簇 rachis 上限），故取 0.75 留余量。
  Out.JoinDistance = FMath::Clamp(Diagonal * 0.005f, 0.15f, 1.5f);
  Out.ContactDistance = FMath::Clamp(FMath::Max(Out.JoinDistance, Diagonal * 0.010f), 0.2f, 1.2f);
  Out.AttachDistance = FMath::Clamp(Diagonal * 0.020f, 0.3f, 3.0f);
  Out.SpanLimit = Diagonal * 0.75f;

  TArray<TArray<int32>> IslandVertices;
  IslandVertices.SetNum(IslandCount);
  for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
    const int32 IslandIndex = Islands.IslandOfVertex[VertexIndex];
    if (IslandVertices.IsValidIndex(IslandIndex)) {
      IslandVertices[IslandIndex].Add(VertexIndex);
    }
  }
  // ORIENT-FIX: 资产 XY 质心，供近水平片判断“朝外”方向。
  double AssetCenterX = 0.0;
  double AssetCenterY = 0.0;
  for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
    const FVector3f Position = GetPosition(VertexIndex);
    AssetCenterX += Position.X;
    AssetCenterY += Position.Y;
  }
  AssetCenterX /= static_cast<double>(VertexCount);
  AssetCenterY /= static_cast<double>(VertexCount);

  Out.Axis.SetNum(IslandCount);
  Out.Length.Init(0.0f, IslandCount);
  Out.Base.SetNum(IslandCount);
  Out.Tip.SetNum(IslandCount);
  Out.Width.Init(0.0f, IslandCount);
  Out.Planarity.Init(0.0f, IslandCount);
  Out.MaxProjection.Init(0.0f, IslandCount);
  for (int32 IslandIndex = 0; IslandIndex < IslandCount; ++IslandIndex) {
    const TArray<int32> &Vertices = IslandVertices[IslandIndex];
    const int32 Count = Vertices.Num();
    const FVector3f FallbackDirection =
        Islands.Direction.IsValidIndex(IslandIndex) ? Islands.Direction[IslandIndex]
                                                    : FVector3f(0.0f, 0.0f, 1.0f);
    const FVector3f FallbackBase = Islands.BasePosition.IsValidIndex(IslandIndex)
                                       ? Islands.BasePosition[IslandIndex]
                                       : FVector3f::ZeroVector;
    if (Count <= 0) {
      Out.Axis[IslandIndex] = FallbackDirection;
      Out.Base[IslandIndex] = FallbackBase;
      Out.Tip[IslandIndex] = FallbackBase;
      continue;
    }
    FVector3d Centroid = FVector3d::ZeroVector;
    for (const int32 VertexIndex : Vertices) {
      Centroid += FVector3d(GetPosition(VertexIndex));
    }
    Centroid = Centroid / static_cast<double>(Count);
    double XX = 0.0, YY = 0.0, ZZ = 0.0, XY = 0.0, XZ = 0.0, YZ = 0.0;
    for (const int32 VertexIndex : Vertices) {
      const FVector3d Delta = FVector3d(GetPosition(VertexIndex)) - Centroid;
      XX += Delta.X * Delta.X;
      YY += Delta.Y * Delta.Y;
      ZZ += Delta.Z * Delta.Z;
      XY += Delta.X * Delta.Y;
      XZ += Delta.X * Delta.Z;
      YZ += Delta.Y * Delta.Z;
    }
    XX /= Count; YY /= Count; ZZ /= Count; XY /= Count; XZ /= Count; YZ /= Count;
    // 幂迭代：三个坐标轴种子各跑一次，取 Rayleigh 商最大者。
    // 单一 (1,0,0) 种子在轴对齐网格上可能恰好落在非主特征方向并保持不动。
    double AxisX = 1.0, AxisY = 0.0, AxisZ = 0.0;
    double BestEigen = -1.0;
    for (int32 SeedIndex = 0; SeedIndex < 3; ++SeedIndex) {
      double SeedX = SeedIndex == 0 ? 1.0 : 0.0;
      double SeedY = SeedIndex == 1 ? 1.0 : 0.0;
      double SeedZ = SeedIndex == 2 ? 1.0 : 0.0;
      for (int32 Iteration = 0; Iteration < 32; ++Iteration) {
        const double NextX = XX * SeedX + XY * SeedY + XZ * SeedZ;
        const double NextY = XY * SeedX + YY * SeedY + YZ * SeedZ;
        const double NextZ = XZ * SeedX + YZ * SeedY + ZZ * SeedZ;
        const double AxisLength = FMath::Sqrt(NextX * NextX + NextY * NextY + NextZ * NextZ);
        if (AxisLength <= 1e-12) {
          break;
        }
        SeedX = NextX / AxisLength;
        SeedY = NextY / AxisLength;
        SeedZ = NextZ / AxisLength;
      }
      const double Eigen =
          XX * SeedX * SeedX + YY * SeedY * SeedY + ZZ * SeedZ * SeedZ +
          2.0 * (XY * SeedX * SeedY + XZ * SeedX * SeedZ + YZ * SeedY * SeedZ);
      if (Eigen > BestEigen) {
        BestEigen = Eigen;
        AxisX = SeedX;
        AxisY = SeedY;
        AxisZ = SeedZ;
      }
    }
    const FVector3f PcaAxis(static_cast<float>(AxisX), static_cast<float>(AxisY), static_cast<float>(AxisZ));
    float LowProjection = TNumericLimits<float>::Max();
    float HighProjection = -TNumericLimits<float>::Max();
    for (const int32 VertexIndex : Vertices) {
      const FVector3d Delta = FVector3d(GetPosition(VertexIndex)) - Centroid;
      const float Projection = static_cast<float>(Delta.X * AxisX + Delta.Y * AxisY + Delta.Z * AxisZ);
      LowProjection = FMath::Min(LowProjection, Projection);
      HighProjection = FMath::Max(HighProjection, Projection);
    }
    const float IslandLength = FMath::Max(HighProjection - LowProjection, 1e-6f);
    double LateralSquared = 0.0;
    FVector3d LowSum = FVector3d::ZeroVector;
    FVector3d HighSum = FVector3d::ZeroVector;
    int32 LowCount = 0;
    int32 HighCount = 0;
    for (const int32 VertexIndex : Vertices) {
      const FVector3f Position = GetPosition(VertexIndex);
      const FVector3d Delta = FVector3d(Position) - Centroid;
      const double Projection = Delta.X * AxisX + Delta.Y * AxisY + Delta.Z * AxisZ;
      const double LateralX = Delta.X - AxisX * Projection;
      const double LateralY = Delta.Y - AxisY * Projection;
      const double LateralZ = Delta.Z - AxisZ * Projection;
      LateralSquared += LateralX * LateralX + LateralY * LateralY + LateralZ * LateralZ;
      if (Projection <= LowProjection + IslandLength * 0.25f) {
        LowSum += FVector3d(Position);
        LowCount += 1;
      }
      if (Projection >= HighProjection - IslandLength * 0.25f) {
        HighSum += FVector3d(Position);
        HighCount += 1;
      }
    }
    LateralSquared /= static_cast<double>(Count);
    FVector3f BandBase = LowCount > 0 ? FVector3f(LowSum / LowCount) : FVector3f(Centroid);
    FVector3f BandTip = HighCount > 0 ? FVector3f(HighSum / HighCount) : FVector3f(Centroid);
    FVector3f Axis = BandTip - BandBase;
    Axis = Axis.SizeSquared() > 1e-12f ? Axis.GetSafeNormal() : PcaAxis;
    // ORIENT-FIX 方向归一：基部=低端（+Z 为上）；近水平片取远离资产中轴的一端为叶尖。
    // 否则 PCA 轴符号不定会让 F4 权重沿“顶->基”增长，整个簇发硬。
    //
    // 双判据（2026-10-10 补充）：原口径 `|Axis.Z| >= 0.2` 时**只看 Z 符号**，径向测试被跳过。
    // 实测两类资产会在这条上失效——拱形羽叶回弯后锚点落在植株外侧、末端指向中心：
    //   Lady_Fern_h9ecnwd_03 的卡 9（|Z| = 0.206）与 h9ecnwd_12 的卡 1（|Z| = 0.850），
    //   锚点半径 26.3 / 10.8cm 而末端半径只有 3.0 / 6.6cm。
    // 此时权重斜坡沿「外侧 -> 中心」增长，视觉上是「叶尖不动、末端动」，与预期完全相反。
    // 因此补一次径向一致性测试：只要末端离植株中轴明显更近（小于基部半径的 1/1.25），
    // 就认定方向反了。系数取 1.25 而非 1.0，是为了把基部/末端 25% 波段质心的正常抖动排除在外，
    // 避免把垂直生长的叶片误翻。
    const double BaseRadius = FMath::Sqrt((BandBase.X - AssetCenterX) * (BandBase.X - AssetCenterX) +
                                          (BandBase.Y - AssetCenterY) * (BandBase.Y - AssetCenterY));
    const double TipRadius = FMath::Sqrt((BandTip.X - AssetCenterX) * (BandTip.X - AssetCenterX) +
                                         (BandTip.Y - AssetCenterY) * (BandTip.Y - AssetCenterY));
    bool bFlipAxis = false;
    if (FMath::Abs(Axis.Z) >= 0.2f) {
      bFlipAxis = Axis.Z < 0.0f;
    } else {
      bFlipAxis = TipRadius < BaseRadius - 1e-6;
    }
    // 竖直护栏：径向测试只在「末端不高于基端」时才有发言权。末端明显高于基端 =
    // 叶片明确向上生长（蕨类叶从冠部向外上长），此时"基端近中心"的径向特征不可信：
    // 回弯叶与外斜叶的径向特征相同而正确方向相反，只有竖直方向能区分。
    // 实测 itx1dbp 的中央立柱簇（band 低端离中心 3.63cm、高端只离 1.42cm、
    // Z 0.31→4.03 向上）被径向测试翻反：簇锚点落到高处、方向朝下，整根立柱
    // 上半段权重钳 0 不动、基部满幅摆动——茎秆/叶片分离。
    const bool bTipAboveBase = BandTip.Z > BandBase.Z + 1e-6;
    if (!bFlipAxis && TipRadius > 0.05 && BaseRadius > TipRadius * 1.25 && !bTipAboveBase) {
      bFlipAxis = true;
    }
    if (bFlipAxis) {
      Axis = -Axis;
      const FVector3f SwapPosition = BandBase;
      BandBase = BandTip;
      BandTip = SwapPosition;
    }
    Out.Axis[IslandIndex] = Axis;
    Out.Length[IslandIndex] = IslandLength;
    Out.Base[IslandIndex] = BandBase;
    Out.Tip[IslandIndex] = BandTip;
    Out.Width[IslandIndex] = static_cast<float>(FMath::Sqrt(FMath::Max(LateralSquared, 0.0)));
    Out.Planarity[IslandIndex] = static_cast<float>(
        LateralSquared / FMath::Max(static_cast<double>(IslandLength) * IslandLength, 1e-9));
    float MaxProjection = 0.0f;
    for (const int32 VertexIndex : Vertices) {
      MaxProjection = FMath::Max(MaxProjection, FVector3f::DotProduct(GetPosition(VertexIndex) - BandBase, Axis));
    }
    Out.MaxProjection[IslandIndex] = MaxProjection;
  }

  // F2 类型：长且细长 -> rachis（叶轴/主枝）；其余 leaflet（叶片/小叶）。
  TArray<float> SortedLengths = Out.Length;
  SortedLengths.Sort();
  const int32 SortedCount = SortedLengths.Num();
  const float LengthP90 =
      SortedCount > 0
          ? SortedLengths[FMath::Min(SortedCount - 1, FMath::FloorToInt(SortedCount * 0.90f))]
          : 0.0f;
  Out.Rachis.Init(0, IslandCount);
  for (int32 IslandIndex = 0; IslandIndex < IslandCount; ++IslandIndex) {
    const float Slenderness = Out.Length[IslandIndex] / FMath::Max(Out.Width[IslandIndex], 1e-6f);
    const bool bLongEnough =
        Out.Length[IslandIndex] >= Diagonal * 0.20f || Out.Length[IslandIndex] >= LengthP90;
    const bool bSlender = Slenderness >= 3.0f;
    const bool bSmallBlade = Out.Length[IslandIndex] < Diagonal * 0.12f;
    if (bLongEnough && bSlender && !bSmallBlade) {
      Out.Rachis[IslandIndex] = 1;
      Out.RachisCount += 1;
    }
  }

  // F3 候选边（一）：贴合 / 基部附着（空间哈希，cell = Rattach）。
  struct FContactCandidate {
    float MinDistance = TNumericLimits<float>::Max();
    int32 VertexA = INDEX_NONE;
    int32 VertexB = INDEX_NONE;
    bool bAttach = false;
    float AttachDistance = TNumericLimits<float>::Max();
    int32 AttachVertexA = INDEX_NONE;
    int32 AttachVertexB = INDEX_NONE;
  };
  struct FAxialCandidate {
    float Distance = TNumericLimits<float>::Max();
    int32 VertexA = INDEX_NONE;
    int32 VertexB = INDEX_NONE;
  };
  TArray<uint8> BaseVertex;
  BaseVertex.Init(0, VertexCount);
  for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
    const int32 IslandIndex = Islands.IslandOfVertex[VertexIndex];
    if (!Out.Base.IsValidIndex(IslandIndex)) {
      continue;
    }
    const float Reach = FMath::Max(Out.Length[IslandIndex] * 0.35f, 0.3f);
    BaseVertex[VertexIndex] =
        FVector3f::DistSquared(GetPosition(VertexIndex), Out.Base[IslandIndex]) <= Reach * Reach ? 1 : 0;
  }
  TMap<uint64, FContactCandidate> ContactPairs;
  const float Cell = FMath::Max(Out.AttachDistance, 1e-3f);
  const float AttachSquared = Out.AttachDistance * Out.AttachDistance;
  TMap<FIntVector, TArray<int32>> VertexGrid;
  VertexGrid.Reserve(VertexCount);
  for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
    const FVector3f Position = GetPosition(VertexIndex);
    const int32 IslandIndex = Islands.IslandOfVertex[VertexIndex];
    const FIntVector Key(FMath::FloorToInt(Position.X / Cell),
                         FMath::FloorToInt(Position.Y / Cell),
                         FMath::FloorToInt(Position.Z / Cell));
    for (int32 OffsetX = -1; OffsetX <= 1; ++OffsetX) {
      for (int32 OffsetY = -1; OffsetY <= 1; ++OffsetY) {
        for (int32 OffsetZ = -1; OffsetZ <= 1; ++OffsetZ) {
          const TArray<int32> *Bucket = VertexGrid.Find(Key + FIntVector(OffsetX, OffsetY, OffsetZ));
          if (!Bucket) {
            continue;
          }
          for (const int32 OtherVertex : *Bucket) {
            const int32 OtherIsland = Islands.IslandOfVertex[OtherVertex];
            if (OtherIsland == IslandIndex) {
              continue;
            }
            const float DistanceSquared = FVector3f::DistSquared(Position, GetPosition(OtherVertex));
            if (DistanceSquared > AttachSquared) {
              continue;
            }
            const bool bVertexFirst = IslandIndex < OtherIsland;
            FContactCandidate &Record = ContactPairs.FindOrAdd(
                AssetHivePlantWind::PlantWindUnitPairKey(IslandIndex, OtherIsland));
            const float Distance = FMath::Sqrt(DistanceSquared);
            if (Distance < Record.MinDistance) {
              Record.MinDistance = Distance;
              Record.VertexA = bVertexFirst ? VertexIndex : OtherVertex;
              Record.VertexB = bVertexFirst ? OtherVertex : VertexIndex;
            }
            if (BaseVertex[VertexIndex] != 0 || BaseVertex[OtherVertex] != 0) {
              if (Distance < Record.AttachDistance) {
                Record.AttachDistance = Distance;
                Record.AttachVertexA = bVertexFirst ? VertexIndex : OtherVertex;
                Record.AttachVertexB = bVertexFirst ? OtherVertex : VertexIndex;
              }
              Record.bAttach = true;
            }
          }
        }
      }
    }
    VertexGrid.FindOrAdd(Key).Add(VertexIndex);
  }

  // F3 候选边（二）：轴向外延（叶轴主轴两端延长线采样命中，补足“小叶基部插在叶轴上”的接缝）。
  TMap<uint64, FAxialCandidate> AxialPairs;
  const float AxialSampleStep = FMath::Max(Out.JoinDistance, 0.5f);
  const float AxialHitTolerance = AxialSampleStep * 1.6f;
  for (int32 IslandIndex = 0; IslandIndex < IslandCount; ++IslandIndex) {
    const FVector3f Direction = Out.Axis[IslandIndex];
    if (Direction.IsNearlyZero()) {
      continue;
    }
    const float IslandLength = FMath::Max(Out.Length[IslandIndex], 1e-6f);
    for (int32 Side = 0; Side < 2; ++Side) {
      const float DirectionSign = Side == 0 ? -1.0f : 1.0f;
      const FVector3f Origin = Side == 0 ? Out.Base[IslandIndex] : Out.Tip[IslandIndex];
      const float Reach = Side == 0 ? IslandLength * 0.6f : IslandLength * 0.9f;
      const int32 Steps = FMath::Max(2, FMath::FloorToInt(Reach / AxialSampleStep));
      for (int32 Step = 1; Step <= Steps; ++Step) {
        const float StepDistance = Reach * static_cast<float>(Step) / static_cast<float>(Steps);
        const FVector3f Sample = Origin + Direction * (StepDistance * DirectionSign);
        const FIntVector SampleKey(FMath::FloorToInt(Sample.X / Cell),
                                   FMath::FloorToInt(Sample.Y / Cell),
                                   FMath::FloorToInt(Sample.Z / Cell));
        int32 NearestHitVertex = INDEX_NONE;
        float NearestHitSquared = TNumericLimits<float>::Max();
        for (int32 OffsetX = -1; OffsetX <= 1; ++OffsetX) {
          for (int32 OffsetY = -1; OffsetY <= 1; ++OffsetY) {
            for (int32 OffsetZ = -1; OffsetZ <= 1; ++OffsetZ) {
              const TArray<int32> *Bucket = VertexGrid.Find(SampleKey + FIntVector(OffsetX, OffsetY, OffsetZ));
              if (!Bucket) {
                continue;
              }
              for (const int32 OtherVertex : *Bucket) {
                const int32 OtherIsland = Islands.IslandOfVertex[OtherVertex];
                if (OtherIsland == IslandIndex) {
                  continue;
                }
                if (AssetHivePlantWind::PlantWindAngleDegrees(Direction, Out.Axis[OtherIsland]) > 50.0f) {
                  continue;
                }
                const float DistanceSquared = FVector3f::DistSquared(Sample, GetPosition(OtherVertex));
                if (DistanceSquared <= AxialHitTolerance * AxialHitTolerance &&
                    DistanceSquared < NearestHitSquared) {
                  NearestHitSquared = DistanceSquared;
                  NearestHitVertex = OtherVertex;
                }
              }
            }
          }
        }
        if (NearestHitVertex == INDEX_NONE) {
          continue;
        }
        const uint64 PairKey = AssetHivePlantWind::PlantWindUnitPairKey(
            IslandIndex, Islands.IslandOfVertex[NearestHitVertex]);
        const float SampleDistance = FMath::Sqrt(NearestHitSquared);
        const FAxialCandidate *Existing = AxialPairs.Find(PairKey);
        if (Existing != nullptr && Existing->Distance <= SampleDistance) {
          continue;
        }
        int32 NearestAxisVertex = INDEX_NONE;
        float NearestAxisSquared = TNumericLimits<float>::Max();
        for (int32 OffsetX = -1; OffsetX <= 1; ++OffsetX) {
          for (int32 OffsetY = -1; OffsetY <= 1; ++OffsetY) {
            for (int32 OffsetZ = -1; OffsetZ <= 1; ++OffsetZ) {
              const TArray<int32> *Bucket = VertexGrid.Find(SampleKey + FIntVector(OffsetX, OffsetY, OffsetZ));
              if (!Bucket) {
                continue;
              }
              for (const int32 AxisVertex : *Bucket) {
                if (Islands.IslandOfVertex[AxisVertex] != IslandIndex) {
                  continue;
                }
                const float DistanceSquared = FVector3f::DistSquared(Sample, GetPosition(AxisVertex));
                if (DistanceSquared < NearestAxisSquared) {
                  NearestAxisSquared = DistanceSquared;
                  NearestAxisVertex = AxisVertex;
                }
              }
            }
          }
        }
        const bool bIslandFirst = IslandIndex < Islands.IslandOfVertex[NearestHitVertex];
        const int32 AxisVertex = NearestAxisVertex != INDEX_NONE ? NearestAxisVertex : NearestHitVertex;
        FAxialCandidate &Record = AxialPairs.FindOrAdd(PairKey);
        Record.Distance = SampleDistance;
        Record.VertexA = bIslandFirst ? AxisVertex : NearestHitVertex;
        Record.VertexB = bIslandFirst ? NearestHitVertex : AxisVertex;
      }
    }
  }

  // F3 归组：Kruskal（结构过滤 + 每簇 rachis 上限 2 + 簇跨度上限）。
  struct FMergeEdge {
    int32 Kind = 2;  // 0 = 轴向外延，1 = 基部附着，2 = 贴合
    float Distance = 0.0f;
    int32 IslandA = INDEX_NONE;
    int32 IslandB = INDEX_NONE;
    int32 VertexA = INDEX_NONE;
    int32 VertexB = INDEX_NONE;
  };
  TArray<FMergeEdge> Edges;
  Out.CandidatePairCount = ContactPairs.Num();
  TSet<uint64> FallbackStructuralPairs;
  for (const TPair<uint64, FAxialCandidate> &Pair : AxialPairs) {
    const int32 IslandA = static_cast<int32>(Pair.Key >> 32);
    const int32 IslandB = static_cast<int32>(Pair.Key & 0xFFFFFFFFull);
    FallbackStructuralPairs.Add(Pair.Key);
    if (Out.Rachis[IslandA] == 0 && Out.Rachis[IslandB] == 0) {
      continue;
    }
    if (AssetHivePlantWind::PlantWindAngleDegrees(Out.Axis[IslandA], Out.Axis[IslandB]) > 50.0f) {
      continue;
    }
    FMergeEdge Edge;
    Edge.Kind = 0;
    Edge.Distance = Pair.Value.Distance;
    Edge.IslandA = IslandA;
    Edge.IslandB = IslandB;
    Edge.VertexA = Pair.Value.VertexA;
    Edge.VertexB = Pair.Value.VertexB;
    Edges.Add(Edge);
  }
  for (const TPair<uint64, FContactCandidate> &Pair : ContactPairs) {
    const FContactCandidate &Record = Pair.Value;
    const int32 IslandA = static_cast<int32>(Pair.Key >> 32);
    const int32 IslandB = static_cast<int32>(Pair.Key & 0xFFFFFFFFull);
    const bool bBothRachis = Out.Rachis[IslandA] != 0 && Out.Rachis[IslandB] != 0;
    if (bBothRachis) {
      continue;  // 纯贴合平行双轴不并
    }
    if (Record.bAttach) {
      FallbackStructuralPairs.Add(Pair.Key);
    }
    const bool bOneRachis = Out.Rachis[IslandA] != 0 || Out.Rachis[IslandB] != 0;
    if (Record.MinDistance <= Out.JoinDistance) {
      const float AngleLimit = bOneRachis ? 65.0f : 35.0f;
      if (AssetHivePlantWind::PlantWindAngleDegrees(Out.Axis[IslandA], Out.Axis[IslandB]) <= AngleLimit ||
          Record.bAttach) {
        FMergeEdge Edge;
        Edge.Kind = 2;
        Edge.Distance = Record.MinDistance;
        Edge.IslandA = IslandA;
        Edge.IslandB = IslandB;
        Edge.VertexA = Record.VertexA;
        Edge.VertexB = Record.VertexB;
        Edges.Add(Edge);
      }
    }
    if (Record.bAttach && Record.AttachVertexA != INDEX_NONE &&
        Record.AttachDistance <= Out.AttachDistance) {
      FMergeEdge Edge;
      Edge.Kind = 1;
      Edge.Distance = FMath::Min(Record.AttachDistance, Record.MinDistance);
      Edge.IslandA = IslandA;
      Edge.IslandB = IslandB;
      Edge.VertexA = Record.AttachVertexA;
      Edge.VertexB = Record.AttachVertexB;
      Edges.Add(Edge);
    }
  }
  Edges.Sort([](const FMergeEdge &A, const FMergeEdge &B) {
    if (A.Kind != B.Kind) {
      return A.Kind < B.Kind;
    }
    if (A.Distance != B.Distance) {
      return A.Distance < B.Distance;
    }
    if (A.IslandA != B.IslandA) {
      return A.IslandA < B.IslandA;
    }
    return A.IslandB < B.IslandB;
  });

  TArray<int32> Parents;
  Parents.SetNumUninitialized(IslandCount);
  TArray<int32> RootRachisCount;
  RootRachisCount.SetNumUninitialized(IslandCount);
  TArray<FVector3f> RootBoundsMin;
  RootBoundsMin.SetNumUninitialized(IslandCount);
  TArray<FVector3f> RootBoundsMax;
  RootBoundsMax.SetNumUninitialized(IslandCount);
  for (int32 IslandIndex = 0; IslandIndex < IslandCount; ++IslandIndex) {
    Parents[IslandIndex] = IslandIndex;
    RootRachisCount[IslandIndex] = Out.Rachis[IslandIndex] != 0 ? 1 : 0;
    FVector3f BoundsMin(TNumericLimits<float>::Max());
    FVector3f BoundsMax(-TNumericLimits<float>::Max());
    for (const int32 VertexIndex : IslandVertices[IslandIndex]) {
      const FVector3f Position = GetPosition(VertexIndex);
      for (int32 AxisIndex = 0; AxisIndex < 3; ++AxisIndex) {
        BoundsMin[AxisIndex] = FMath::Min(BoundsMin[AxisIndex], Position[AxisIndex]);
        BoundsMax[AxisIndex] = FMath::Max(BoundsMax[AxisIndex], Position[AxisIndex]);
      }
    }
    RootBoundsMin[IslandIndex] = BoundsMin;
    RootBoundsMax[IslandIndex] = BoundsMax;
  }
  for (const FMergeEdge &Edge : Edges) {
    int32 RootA = Edge.IslandA;
    while (Parents[RootA] != RootA) {
      Parents[RootA] = Parents[Parents[RootA]];
      RootA = Parents[RootA];
    }
    int32 RootB = Edge.IslandB;
    while (Parents[RootB] != RootB) {
      Parents[RootB] = Parents[Parents[RootB]];
      RootB = Parents[RootB];
    }
    if (RootA == RootB) {
      continue;
    }
    bool bAccepted = false;
    if (RootRachisCount[RootA] + RootRachisCount[RootB] > 2) {
      Out.RejectedByRachisCapacity += 1;
    } else if (RootRachisCount[RootA] == 1 && RootRachisCount[RootB] == 1 && Edge.Kind == 2) {
      Out.RejectedParallelRachis += 1;
    } else {
      FVector3f MergedMin;
      FVector3f MergedMax;
      for (int32 AxisIndex = 0; AxisIndex < 3; ++AxisIndex) {
        MergedMin[AxisIndex] = FMath::Min(RootBoundsMin[RootA][AxisIndex], RootBoundsMin[RootB][AxisIndex]);
        MergedMax[AxisIndex] = FMath::Max(RootBoundsMax[RootA][AxisIndex], RootBoundsMax[RootB][AxisIndex]);
      }
      if ((MergedMax - MergedMin).Size() > Out.SpanLimit) {
        Out.RejectedBySpan += 1;
      } else {
        Parents[RootB] = RootA;
        RootRachisCount[RootA] += RootRachisCount[RootB];
        RootBoundsMin[RootA] = MergedMin;
        RootBoundsMax[RootA] = MergedMax;
        Out.MergedPairCount += 1;
        bAccepted = true;
      }
    }
    Out.StructuralIslandPairs.Add(AssetHivePlantWind::PlantWindUnitPairKey(Edge.IslandA, Edge.IslandB));
    if (!bAccepted && Edge.VertexA != INDEX_NONE && Edge.VertexB != INDEX_NONE &&
        Edge.VertexA != Edge.VertexB) {
      AssetHivePlantWind::FPlantWindStructuralSeam Seam;
      Seam.VertexA = Edge.VertexA;
      Seam.VertexB = Edge.VertexB;
      Seam.BlendWeight = Edge.Kind == 2 ? 0.30f : (Edge.Kind == 1 ? 0.35f : 0.25f);
      Out.StructuralSeams.Add(Seam);
    }
  }
  // 结构顶点对：attach / axial 关系本身也直接对插（低权重区，叶尖不参与）。
  for (const TPair<uint64, FContactCandidate> &Pair : ContactPairs) {
    const FContactCandidate &Record = Pair.Value;
    if (!Record.bAttach || Record.AttachVertexA == INDEX_NONE || Record.AttachVertexB == INDEX_NONE) {
      continue;
    }
    if (Record.AttachDistance > FMath::Max(Out.AttachDistance, Out.ContactDistance)) {
      continue;
    }
    AssetHivePlantWind::FPlantWindStructuralSeam Seam;
    Seam.VertexA = Record.AttachVertexA;
    Seam.VertexB = Record.AttachVertexB;
    Seam.BlendWeight = 0.35f;
    Out.StructuralSeams.Add(Seam);
  }
  for (const TPair<uint64, FAxialCandidate> &Pair : AxialPairs) {
    if (Pair.Value.VertexA == INDEX_NONE || Pair.Value.VertexB == INDEX_NONE ||
        Pair.Value.VertexA == Pair.Value.VertexB) {
      continue;
    }
    AssetHivePlantWind::FPlantWindStructuralSeam Seam;
    Seam.VertexA = Pair.Value.VertexA;
    Seam.VertexB = Pair.Value.VertexB;
    Seam.BlendWeight = 0.25f;
    Out.StructuralSeams.Add(Seam);
  }
  auto FindRoot = [&Parents](int32 Index) {
    while (Parents[Index] != Index) {
      Parents[Index] = Parents[Parents[Index]];
      Index = Parents[Index];
    }
    return Index;
  };

  // 邻近合并（2026-10-10）：贴合且方向相近的连通片必须共用同一个风单元。
  //
  // 症状：Lady_Fern_h9ecnwd_14 的卡 0（9216 顶点）与卡 1（1332 顶点）最近顶点只差 0.02cm
  //   ——本质是同一片叶子——但锚点模长 7.28cm vs 1.95cm。F3 的合并判据（rachis<=2、跨度上限、
  //   平行双轴拒绝）没有把它们并起来，于是两张卡各持一条独立梯度：被切开的位置整体平移 5.3cm
  //   量级，视觉上就是"茎秆与叶片分离"。Lady_Fern_h9ecnwd_03 的卡 12/13/14 同理（各 3129 顶点，
  //   互相只差 0.01~0.17cm，锚点却相距 3.6cm）。
  //
  // 两道护栏（离线实测，缺一不可）：
  //   1) 合并距离（2026-10-15 由 0.5cm 重标定为 1.2cm）：只并"根部相接"的片，不能传递
  //      级联。取 2.0cm 会一路传递合并，实测本地 Megascans 蕨 Var4 从 14 张卡并到 1 张，
  //      整株退化成刚性整体运动，比现状更糟；1.2cm 是覆盖"蕨类叶轴-子叶根部间隙"所需的下限。
  //      Beech_Fern_axz0tqu_09（整条羽叶 = 叶轴 + 全部子叶）实测：源网格在 0.5cm 下仍是
  //      4 个风单元（24 片 → 19/2/2/1），裁切网格按 UV0 回查后 22 片落卡 3、片 6 落卡 2、
  //      片 3 落卡 1，三张卡的 tip 相距 6~9cm —— 同一片叶子被切成三条独立梯度，视觉上就是
  //      "茎秆与叶片分离"。逐距扫描（源网格，MergeMode=ConnectedCluster）：
  //      axz0tqu 09：0.5→4 簇、1.0→2、1.2→1；同族 01：6→2→2；03：12→6→5；04：7→4→2；
  //      06：2→1→1。即 1.2cm 只把"本就是一条羽叶"的碎片收回一个风单元，不会把多羽叶整株并成一张。
  //      SyntheticWindFernWideGap 用例的 8mm 间隙在 1.2cm 下仍只并该并的两片（3.8cm 外的
  //      独立叶片照旧独立，卡片数断言 2 不变）；FernMerge 用例断言 1 张同样不变。
  //   2) 并集跨度不得超过"两片各自沿自身轴跨度之和"的 1.6 倍。不能拿并集直接和固定阈值比：
  //      换锚轴后，原本沿自身轴 16cm 的片在新轴上会被量成 29cm——那是"换尺子"造成的假超标，
  //      会把本该粘合的两段羽叶挡在门外（bvxkwlf_13 实测就被这条挡住）。
  // 角度阈值 70°：羽叶是拱形，同一片叶被切成两段时段间本来就有明显弯折。
  //   bvxkwlf_13 实测两轴夹角 46.371°，45° 阈值恰好把它挡在门外，导致主干与羽叶分离
  //   （跨卡接触面 50626 对顶点相对错动 1.26cm）。放宽到 70° 后该资产并成 1 张卡、错动归零；
  //   全家族 01/03/11/13/14/15 六个变体实测跨卡位移差全部为 0.000cm。
  // rachis 容量上限放开（64）：1.2cm 的根部贴合距离配合"并集跨度 ≤ 各自跨度之和×1.6"已足以
  //   挡住级联（离线扫距里 100+ 片的多羽叶资产在 1.2cm 下仍保留 2~5 个风单元），再加严会误伤
  //   SyntheticWindFernWideGap 这类"三片都应并入同一风单元"的合法用例。
  constexpr float ProximityMergeDistance = 1.2f;
  constexpr float ProximityMergeAngleDegrees = 70.0f;
  constexpr int32 ProximityMergeMaxRachis = 64;
  constexpr float ProximityMergeSpanRatio = 1.6f;
  {
    struct FProximityCandidate {
      int32 IslandA = INDEX_NONE;
      int32 IslandB = INDEX_NONE;
      float ProximityDistanceSquared = 0.0f;
    };
    TArray<FProximityCandidate> Candidates;
    TSet<uint64> SeenPairs;
    TMap<FIntVector, TArray<int32>> ProximityGrid;
    ProximityGrid.Reserve(VertexCount);
    const float ProximityCell = ProximityMergeDistance;
    const float ProximitySquared = ProximityMergeDistance * ProximityMergeDistance;
    const float CosMergeAngle = FMath::Cos(FMath::DegreesToRadians(ProximityMergeAngleDegrees));
    for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
      const FVector3f Position = GetPosition(VertexIndex);
      const int32 IslandIndex = Islands.IslandOfVertex[VertexIndex];
      const FIntVector Key(FMath::FloorToInt(Position.X / ProximityCell),
                           FMath::FloorToInt(Position.Y / ProximityCell),
                           FMath::FloorToInt(Position.Z / ProximityCell));
      for (int32 OffsetX = -1; OffsetX <= 1; ++OffsetX) {
        for (int32 OffsetY = -1; OffsetY <= 1; ++OffsetY) {
          for (int32 OffsetZ = -1; OffsetZ <= 1; ++OffsetZ) {
            const TArray<int32> *Bucket =
                ProximityGrid.Find(Key + FIntVector(OffsetX, OffsetY, OffsetZ));
            if (!Bucket) {
              continue;
            }
            for (const int32 OtherVertex : *Bucket) {
              const int32 OtherIsland = Islands.IslandOfVertex[OtherVertex];
              if (OtherIsland == IslandIndex) {
                continue;
              }
              if (FVector3f::DotProduct(Out.Axis[IslandIndex], Out.Axis[OtherIsland]) <
                  CosMergeAngle) {
                continue;
              }
              const int32 ProximityLowIsland = FMath::Min(IslandIndex, OtherIsland);
              const int32 ProximityHighIsland = FMath::Max(IslandIndex, OtherIsland);
              const uint64 ProximityPairKey = AssetHivePlantWind::PlantWindUnitPairKey(
                  ProximityLowIsland, ProximityHighIsland);
              if (SeenPairs.Contains(ProximityPairKey)) {
                continue;
              }
              const float ProximityDistanceSquared =
                  FVector3f::DistSquared(Position, GetPosition(OtherVertex));
              if (ProximityDistanceSquared > ProximitySquared) {
                continue;
              }
              SeenPairs.Add(ProximityPairKey);
              FProximityCandidate NewCandidate;
              NewCandidate.IslandA = ProximityLowIsland;
              NewCandidate.IslandB = ProximityHighIsland;
              NewCandidate.ProximityDistanceSquared = ProximityDistanceSquared;
              Candidates.Add(NewCandidate);
            }
          }
        }
      }
      ProximityGrid.FindOrAdd(Key).Add(VertexIndex);
    }
    Candidates.Sort([](const FProximityCandidate &Left, const FProximityCandidate &Right) {
      return Left.ProximityDistanceSquared < Right.ProximityDistanceSquared;
    });

    auto IslandProjectionRange = [&](int32 IslandIndex, int32 AnchorIsland,
                                     float &OutLow, float &OutHigh) {
      const FVector3f &Anchor = Out.Base[AnchorIsland];
      const FVector3f &Axis = Out.Axis[AnchorIsland];
      OutLow = TNumericLimits<float>::Max();
      OutHigh = -TNumericLimits<float>::Max();
      for (const int32 VertexIndex : IslandVertices[IslandIndex]) {
        const float Projection = FVector3f::DotProduct(GetPosition(VertexIndex) - Anchor, Axis);
        OutLow = FMath::Min(OutLow, Projection);
        OutHigh = FMath::Max(OutHigh, Projection);
      }
    };

    TArray<int32> ProximityRootAnchor;
    TArray<int32> ProximityRootRachisCount;
    ProximityRootAnchor.Init(INDEX_NONE, IslandCount);
    ProximityRootRachisCount.Init(0, IslandCount);
    for (int32 IslandIndex = 0; IslandIndex < IslandCount; ++IslandIndex) {
      ProximityRootAnchor[IslandIndex] = IslandIndex;
      ProximityRootRachisCount[IslandIndex] = Out.Rachis[IslandIndex] != 0 ? 1 : 0;
    }
    for (const FProximityCandidate &ProximityCandidate : Candidates) {
      const int32 ProximityRootA = FindRoot(ProximityCandidate.IslandA);
      const int32 ProximityRootB = FindRoot(ProximityCandidate.IslandB);
      if (ProximityRootA == ProximityRootB) {
        continue;
      }
      if (ProximityRootRachisCount[ProximityRootA] + ProximityRootRachisCount[ProximityRootB] > ProximityMergeMaxRachis) {
        Out.ProximityRejectedByRachis += 1;
        continue;
      }
      const int32 AnchorA = ProximityRootAnchor[ProximityRootA];
      const int32 AnchorB = ProximityRootAnchor[ProximityRootB];
      if (!Out.Length.IsValidIndex(AnchorA) || !Out.Length.IsValidIndex(AnchorB)) {
        continue;
      }
      const int32 NewAnchor =
          Out.Length[AnchorA] >= Out.Length[AnchorB] ? AnchorA : AnchorB;
      // 并集在新锚轴上的跨度，与"两片各自沿自身轴的跨度之和"比较，消除换尺子效应。
      float OwnLowA = 0.0f, OwnHighA = 0.0f, OwnLowB = 0.0f, OwnHighB = 0.0f;
      IslandProjectionRange(AnchorA, AnchorA, OwnLowA, OwnHighA);
      IslandProjectionRange(AnchorB, AnchorB, OwnLowB, OwnHighB);
      const float OwnSpanSum =
          FMath::Max((OwnHighA - OwnLowA) + (OwnHighB - OwnLowB), 1e-6f);
      float ProximitySpanLow = TNumericLimits<float>::Max();
      float ProximitySpanHigh = -TNumericLimits<float>::Max();
      for (const int32 IslandIndex : {AnchorA, AnchorB}) {
        float Low = 0.0f;
        float High = 0.0f;
        IslandProjectionRange(IslandIndex, NewAnchor, Low, High);
        ProximitySpanLow = FMath::Min(ProximitySpanLow, Low);
        ProximitySpanHigh = FMath::Max(ProximitySpanHigh, High);
      }
      if (ProximitySpanHigh - ProximitySpanLow > OwnSpanSum * ProximityMergeSpanRatio) {
        Out.ProximityRejectedBySpan += 1;
        continue;
      }
      Parents[ProximityRootB] = ProximityRootA;
      ProximityRootAnchor[ProximityRootA] = NewAnchor;
      ProximityRootRachisCount[ProximityRootA] += ProximityRootRachisCount[ProximityRootB];
      Out.ProximityMerges += 1;
    }
  }

  // F4 簇参数：方向 = 簇内最长 rachis 轴（无 rachis 取最长片轴）；锚点 = rachis 基
  //（无 rachis 取最低 25% 顶点质心）；权重 = 沿簇轴投影 0..1。
  TArray<TArray<int32>> ClusterMembers;
  {
    TArray<int32> ClusterByRoot;
    ClusterByRoot.Init(INDEX_NONE, IslandCount);
    for (int32 IslandIndex = 0; IslandIndex < IslandCount; ++IslandIndex) {
      const int32 Root = FindRoot(IslandIndex);
      if (!ClusterByRoot.IsValidIndex(Root)) {
        continue;
      }
      if (ClusterByRoot[Root] == INDEX_NONE) {
        ClusterByRoot[Root] = ClusterMembers.AddDefaulted();
      }
      ClusterMembers[ClusterByRoot[Root]].Add(IslandIndex);
    }
  }
  const int32 ClusterCount = ClusterMembers.Num();
  Out.ClusterOfIsland.Init(INDEX_NONE, IslandCount);
  Out.ClusterBase.SetNum(ClusterCount);
  Out.ClusterDirection.SetNum(ClusterCount);
  Out.ClusterWindPosition.SetNum(ClusterCount);
  Out.ClusterMaxProjection.Init(0.0f, ClusterCount);
  for (int32 ClusterIndex = 0; ClusterIndex < ClusterCount; ++ClusterIndex) {
    const TArray<int32> &Members = ClusterMembers[ClusterIndex];
    int32 RachisIsland = INDEX_NONE;
    int32 LongestIsland = Members.Num() > 0 ? Members[0] : INDEX_NONE;
    for (const int32 IslandIndex : Members) {
      Out.ClusterOfIsland[IslandIndex] = ClusterIndex;
      if (Out.Rachis[IslandIndex] != 0 &&
          (RachisIsland == INDEX_NONE || Out.Length[IslandIndex] > Out.Length[RachisIsland])) {
        RachisIsland = IslandIndex;
      }
      if (LongestIsland != INDEX_NONE && Out.Length[IslandIndex] > Out.Length[LongestIsland]) {
        LongestIsland = IslandIndex;
      }
    }
    if (LongestIsland == INDEX_NONE) {
      continue;
    }
    const int32 AnchorIsland = RachisIsland != INDEX_NONE ? RachisIsland : LongestIsland;
    FVector3f Anchor = Out.Base[AnchorIsland];
    FVector3f Basis = Out.Axis[AnchorIsland];
    if (RachisIsland == INDEX_NONE) {
      float MinZ = TNumericLimits<float>::Max();
      float MaxZ = -TNumericLimits<float>::Max();
      for (const int32 IslandIndex : Members) {
        for (const int32 VertexIndex : IslandVertices[IslandIndex]) {
          const float Z = GetPosition(VertexIndex).Z;
          MinZ = FMath::Min(MinZ, Z);
          MaxZ = FMath::Max(MaxZ, Z);
        }
      }
      const float HeightRange = FMath::Max(MaxZ - MinZ, 1e-6f);
      FVector3d LowSum = FVector3d::ZeroVector;
      int32 LowCount = 0;
      for (const int32 IslandIndex : Members) {
        for (const int32 VertexIndex : IslandVertices[IslandIndex]) {
          const FVector3f Position = GetPosition(VertexIndex);
          if (Position.Z <= MinZ + HeightRange * 0.25f) {
            LowSum += FVector3d(Position);
            LowCount += 1;
          }
        }
      }
      Anchor = LowCount > 0 ? FVector3f(LowSum / LowCount) : Out.Base[LongestIsland];
      Basis = Out.Axis[LongestIsland];
    }
    Out.ClusterBase[ClusterIndex] = Anchor;
    Out.ClusterDirection[ClusterIndex] = Basis;
    Out.ClusterWindPosition[ClusterIndex] = Islands.TipPosition.IsValidIndex(AnchorIsland)
                                                 ? Islands.TipPosition[AnchorIsland]
                                                 : Out.Tip[AnchorIsland];
    float ClusterMaxProjection = 0.0f;
    for (const int32 IslandIndex : Members) {
      for (const int32 VertexIndex : IslandVertices[IslandIndex]) {
        ClusterMaxProjection = FMath::Max(
            ClusterMaxProjection,
            FVector3f::DotProduct(GetPosition(VertexIndex) - Anchor, Basis));
      }
    }
    Out.ClusterMaxProjection[ClusterIndex] = FMath::Max(ClusterMaxProjection, 1e-6f);
  }
  Out.ClusterCount = ClusterCount;
  for (const TArray<int32> &Members : ClusterMembers) {
    Out.LargestClusterIslands = FMath::Max(Out.LargestClusterIslands, Members.Num());
  }
  Out.LargestClusterShare = IslandCount > 0
                                ? static_cast<float>(Out.LargestClusterIslands) / static_cast<float>(IslandCount)
                                : 0.0f;

  // 回退判据：结构归组几乎不成立且几乎全是细长 rachis -> 逐片独立相位 + 基部接缝焊接。
  //
  // 邻近合并必须计入分子（2026-10-10）：Lady_Fern_h9ecnwd_14 的 3 个连通片全是 rachis
  // （RachisShare = 1.0）而 F3 合并对数为 0，原式必然触发回退——**这张资产从来没走过结构归组**，
  // 叶轴与子叶各自成风单元、锚点相距 5.3cm，"茎秆叶片分离"就是这么来的。邻近合并既然把
  // "贴合且同向"的片并了起来，就说明这个资产的结构归组是有效的，不应再回退。
  // A proximity-only attachment is valid even when the structural pass found zero edges.
  const float EffectiveMergeRatio = static_cast<float>(Out.MergedPairCount + Out.ProximityMerges) /
      FMath::Max(1, Out.CandidatePairCount + Out.ProximityMerges);
  const float RachisShare = static_cast<float>(Out.RachisCount) / static_cast<float>(IslandCount);
  Out.bFallbackPerIsland = EffectiveMergeRatio < 0.15f && RachisShare > 0.70f;
  if (Out.bFallbackPerIsland) {
    Out.StructuralIslandPairs = FallbackStructuralPairs;
    Out.ClusterOfIsland.SetNum(IslandCount);
    Out.ClusterBase.SetNum(IslandCount);
    Out.ClusterDirection.SetNum(IslandCount);
    Out.ClusterWindPosition.SetNum(IslandCount);
    Out.ClusterMaxProjection.SetNum(IslandCount);
    for (int32 IslandIndex = 0; IslandIndex < IslandCount; ++IslandIndex) {
      Out.ClusterOfIsland[IslandIndex] = IslandIndex;
      Out.ClusterBase[IslandIndex] = Out.Base[IslandIndex];
      Out.ClusterDirection[IslandIndex] = Out.Axis[IslandIndex];
      Out.ClusterWindPosition[IslandIndex] =
          Islands.TipPosition.IsValidIndex(IslandIndex) ? Islands.TipPosition[IslandIndex]
                                                        : Out.Tip[IslandIndex];
      Out.ClusterMaxProjection[IslandIndex] = FMath::Max(Out.MaxProjection[IslandIndex], 1e-6f);
    }
    Out.ClusterCount = IslandCount;
  }
  for (const uint64 PairKey : Out.StructuralIslandPairs) {
    const int32 IslandA = static_cast<int32>(PairKey >> 32);
    const int32 IslandB = static_cast<int32>(PairKey & 0xFFFFFFFFull);
    if (!Out.ClusterOfIsland.IsValidIndex(IslandA) || !Out.ClusterOfIsland.IsValidIndex(IslandB)) {
      continue;
    }
    const int32 ClusterA = Out.ClusterOfIsland[IslandA];
    const int32 ClusterB = Out.ClusterOfIsland[IslandB];
    if (ClusterA == ClusterB) {
      continue;
    }
    Out.StructuralClusterPairs.Add(AssetHivePlantWind::PlantWindUnitPairKey(ClusterA, ClusterB));
  }
  return true;
}

static bool ComputePlantWindFronds(FMeshDescription &Mesh,
                                   const FPlantWindIslandParameters &Islands,
                                   EPlantWindFrondMergeMode MergeMode,
                                   FPlantWindFrondParameters &Out,
                                   FPlantWindFernStructure *OutFernStructure = nullptr) {
  Out = FPlantWindFrondParameters();
  const int32 IslandCount = Islands.Num();
  const int32 VertexCount = Mesh.Vertices().Num();
  if (IslandCount <= 0 || VertexCount <= 0 ||
      Islands.IslandOfVertex.Num() < VertexCount) {
    return false;
  }
  FStaticMeshAttributes Attributes(Mesh);
  Attributes.Register(true);
  TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();

  // 合并模式：
  //   ConnectedCluster（Fern）—— F1–F6 结构化推导：逐片 PCA 结构轴 + rachis/leaflet 类型 +
  //     结构邻接归组（贴合/基部附着/轴向外延）+ 簇参数（方向/锚点/沿轴权重）+ F5 结构接缝焊接
  //     + 每簇哈希相位。旧版（v6/v7）的“core + satellite 径向方位”启发式已被 F1–F6 取代：
  //     旧版按 1–2cm 接触全量合并会把冠部相接的蕨类整株并成一个风单元（“整株蒲扇式倒伏”），
  //     v7 的 core 判定又依赖径向方位，无法处理多枝叶朝外延伸类资产（蕨类/小灌木/丛状半球草本）。
  //   FrondLike（Grass）—— 主籽 + 短子叶的连通簇合并（下面 Grass 路径）。
  //   None（Bush）—— 逐片记录，branch2 走 UV3。
  if (MergeMode == EPlantWindFrondMergeMode::ConnectedCluster) {
    // Fern 结构化风推导（2026-10-09 定稿 F1–F6；离线原型 fern-rule5.cjs，24 个 Megascans
    // 植被样本全量回归）：逐片 PCA 结构轴 -> rachis/leaflet 类型 -> 结构邻接归组（贴合 / 基部
    // 附着 / 轴向外延，硬约束 = 每簇 <=2 条 rachis 且纯平行贴合双轴不并 + 簇跨度上限）->
    // 簇参数（方向 = 簇内最长 rachis 轴，锚点 = rachis 基，权重 = 沿簇轴投影）-> F5 结构接缝
    // 焊接（BlendPlantWindSeams）-> 每簇哈希相位（方向抖动 + ripple）。
    // 不透明确切（_OPAQUE）网格可能有数万个碎片，per-frond 推导过重；该路径由 CardReference
    // 覆盖，找不到参考时回退到逐片参数。
    constexpr int32 MaxFernIslandsForPerFrond = 2048;
    if (IslandCount > MaxFernIslandsForPerFrond) {
      return false;
    }
    FPlantWindFernStructure Structure;
    if (!ComputePlantWindFernStructure(
            VertexCount,
            [&Positions](int32 VertexIndex) {
              return Positions[FVertexID(VertexIndex)];
            },
            Islands, Structure)) {
      return false;
    }
    if (Structure.ClusterCount <= 0) {
      return false;
    }
    if (OutFernStructure != nullptr) {
      *OutFernStructure = Structure;
    }
    Out.FrondOfIsland.Init(INDEX_NONE, IslandCount);
    Out.BasePosition.SetNum(Structure.ClusterCount);
    Out.TipPosition.SetNum(Structure.ClusterCount);
    Out.Direction.SetNum(Structure.ClusterCount);
    Out.MaxProjection.Init(0.0f, Structure.ClusterCount);
    for (int32 IslandIndex = 0; IslandIndex < IslandCount; ++IslandIndex) {
      const int32 ClusterIndex =
          Structure.ClusterOfIsland.IsValidIndex(IslandIndex)
              ? Structure.ClusterOfIsland[IslandIndex]
              : INDEX_NONE;
      Out.FrondOfIsland[IslandIndex] = ClusterIndex;
      if (!Structure.ClusterBase.IsValidIndex(ClusterIndex)) {
        continue;
      }
      Out.BasePosition[ClusterIndex] = Structure.ClusterBase[ClusterIndex];
      Out.TipPosition[ClusterIndex] =
          Structure.ClusterWindPosition.IsValidIndex(ClusterIndex)
              ? Structure.ClusterWindPosition[ClusterIndex]
              : Structure.ClusterBase[ClusterIndex];
      Out.Direction[ClusterIndex] = Structure.ClusterDirection[ClusterIndex];
      Out.MaxProjection[ClusterIndex] =
          FMath::Max(Structure.ClusterMaxProjection[ClusterIndex], 1e-6f);
    }
    Out.ConsolidatedFrondCount = Structure.ClusterCount;
    Out.JoinDistance = Structure.JoinDistance;
    return Out.Num() > 0;
  }

  // ---- Grass / FrondLike 路径（Fern 已在上面走 F1–F6 结构归组）----
  // 连通片按跨片近邻合并：顶点距离 <= JoinDistance 视为同一结构（叶轴-叶柄交界）。
  TArray<int32> Parents;
  Parents.SetNumUninitialized(IslandCount);
  for (int32 IslandIndex = 0; IslandIndex < IslandCount; ++IslandIndex) {
    Parents[IslandIndex] = IslandIndex;
  }
  auto FindRoot = [&Parents](int32 Index) {
    while (Parents[Index] != Index) {
      Parents[Index] = Parents[Parents[Index]];
      Index = Parents[Index];
    }
    return Index;
  };
  const FVector3f MeshSize = Islands.MeshMax - Islands.MeshMin;
  const float MeshDiagonal = MeshSize.Size();
  // 合并距离（2026-10-07 v6）：Grass frond 判定保持 v4 的小距离；Fern 的叶轴-羽片
  // 根部间隙实测 6–12mm，必须放宽到 ≥1.0cm 才能全量覆盖（离线回归：1.0cm 时所有
  // 测试蕨类的 ≤10mm 跨单元顶点对归零），上限 2.0cm 防止无关结构过度并入。
  const float JoinDistance =
      MergeMode == EPlantWindFrondMergeMode::ConnectedCluster
          ? FMath::Clamp(MeshDiagonal * 0.014f, 1.0f, 2.0f)
          : FMath::Clamp(MeshDiagonal * 0.004f, 0.1f, 0.5f);
  Out.JoinDistance = JoinDistance;
  {
    const float JoinDistanceSquared = JoinDistance * JoinDistance;
    const float GridCell = FMath::Max(JoinDistance, 1e-3f);
    TMap<FIntVector, TArray<int32>> VertexGrid;
    VertexGrid.Reserve(VertexCount);
    for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
      const FVector3f Position = Positions[FVertexID(VertexIndex)];
      const FIntVector Key(
          FMath::FloorToInt(Position.X / GridCell),
          FMath::FloorToInt(Position.Y / GridCell),
          FMath::FloorToInt(Position.Z / GridCell));
      const int32 IslandIndex = Islands.IslandOfVertex[VertexIndex];
      for (int32 OffsetX = -1; OffsetX <= 1; ++OffsetX) {
        for (int32 OffsetY = -1; OffsetY <= 1; ++OffsetY) {
          for (int32 OffsetZ = -1; OffsetZ <= 1; ++OffsetZ) {
            const TArray<int32> *OtherVertices =
                VertexGrid.Find(Key + FIntVector(OffsetX, OffsetY, OffsetZ));
            if (!OtherVertices) {
              continue;
            }
            for (const int32 OtherVertex : *OtherVertices) {
              const int32 OtherIsland = Islands.IslandOfVertex[OtherVertex];
              if (OtherIsland == IslandIndex ||
                  FVector3f::DistSquared(Position,
                                         Positions[FVertexID(OtherVertex)]) >
                      JoinDistanceSquared) {
                continue;
              }
              const int32 RootA = FindRoot(IslandIndex);
              const int32 RootB = FindRoot(OtherIsland);
              if (RootA != RootB) {
                Parents[RootB] = RootA;
              }
            }
          }
        }
      }
      VertexGrid.FindOrAdd(Key).Add(VertexIndex);
    }
  }

  // 2) 汇总每簇成员与包围盒（用于“叶片簇”结构判定）。
  TArray<int32> ClusterIndexByRoot;
  ClusterIndexByRoot.Init(INDEX_NONE, IslandCount);
  TArray<TArray<int32>> ClusterMembers;
  TArray<int32> ClusterOfIsland;
  ClusterOfIsland.Init(INDEX_NONE, IslandCount);
  for (int32 IslandIndex = 0; IslandIndex < IslandCount; ++IslandIndex) {
    const int32 Root = FindRoot(IslandIndex);
    int32 ClusterIndex = ClusterIndexByRoot[Root];
    if (ClusterIndex == INDEX_NONE) {
      ClusterIndex = ClusterMembers.AddDefaulted();
      ClusterIndexByRoot[Root] = ClusterIndex;
    }
    ClusterMembers[ClusterIndex].Add(IslandIndex);
    ClusterOfIsland[IslandIndex] = ClusterIndex;
  }
  TArray<FVector3f> ClusterMin;
  TArray<FVector3f> ClusterMax;
  ClusterMin.Init(FVector3f(TNumericLimits<float>::Max()), ClusterMembers.Num());
  ClusterMax.Init(FVector3f(-TNumericLimits<float>::Max()), ClusterMembers.Num());
  for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
    const int32 IslandIndex = Islands.IslandOfVertex[VertexIndex];
    const int32 ClusterIndex =
        ClusterOfIsland.IsValidIndex(IslandIndex) ? ClusterOfIsland[IslandIndex]
                                                  : INDEX_NONE;
    if (!ClusterMin.IsValidIndex(ClusterIndex)) {
      continue;
    }
    const FVector3f Position = Positions[FVertexID(VertexIndex)];
    for (int32 Axis = 0; Axis < 3; ++Axis) {
      ClusterMin[ClusterIndex][Axis] =
          FMath::Min(ClusterMin[ClusterIndex][Axis], Position[Axis]);
      ClusterMax[ClusterIndex][Axis] =
          FMath::Max(ClusterMax[ClusterIndex][Axis], Position[Axis]);
    }
  }

  // 3) 结构判定 + 建立风单元：主轴长度至少为参考片长的 2 倍（>=3 片取中位数、2 片取较短者），
  //    且簇跨度不超过主轴长度的 1.8 倍（排除把整株/整丛连成一簇的过度合并）。
  Out.FrondOfIsland.Init(INDEX_NONE, IslandCount);
  auto AddFrond = [&Out](const FVector3f &BasePosition,
                         const FVector3f &WindPosition,
                         const FVector3f &Direction) {
    const int32 FrondIndex = Out.BasePosition.Add(BasePosition);
    Out.TipPosition.Add(WindPosition);
    Out.Direction.Add(Direction);
    Out.MaxProjection.Add(0.0f);
    return FrondIndex;
  };
  for (int32 ClusterIndex = 0; ClusterIndex < ClusterMembers.Num(); ++ClusterIndex) {
    const TArray<int32> &Members = ClusterMembers[ClusterIndex];
    int32 LeadIsland = Members[0];
    for (const int32 IslandIndex : Members) {
      if (Islands.MaxProjection[IslandIndex] >
          Islands.MaxProjection[LeadIsland]) {
        LeadIsland = IslandIndex;
      }
    }
    // Fern：接触连通簇无条件合并；Grass：按“主轴 + 短子叶”结构判定；其余不合并。
    bool bFrondLike = MergeMode == EPlantWindFrondMergeMode::ConnectedCluster;
    if (!bFrondLike && Members.Num() >= 2) {
      TArray<float> Lengths;
      Lengths.Reserve(Members.Num());
      for (const int32 IslandIndex : Members) {
        Lengths.Add(Islands.MaxProjection[IslandIndex]);
      }
      Lengths.Sort();
      const float MaxLength = Lengths.Last();
      const float ReferenceLength =
          Members.Num() >= 3 ? Lengths[Lengths.Num() / 2] : Lengths[0];
      const float ClusterSpan =
          (ClusterMax[ClusterIndex] - ClusterMin[ClusterIndex]).Size();
      bFrondLike =
          MaxLength >= 2.0f * FMath::Max(ReferenceLength, KINDA_SMALL_NUMBER) &&
          ClusterSpan <= MaxLength * 1.8f;
    }
    if (bFrondLike) {
      const int32 FrondIndex = AddFrond(
          Islands.BasePosition[LeadIsland],
          Islands.TipPosition.IsValidIndex(LeadIsland)
              ? Islands.TipPosition[LeadIsland]
              : Islands.BasePosition[LeadIsland],
          Islands.Direction[LeadIsland]);
      for (const int32 IslandIndex : Members) {
        Out.FrondOfIsland[IslandIndex] = FrondIndex;
      }
      Out.ConsolidatedFrondCount += 1;
    } else {
      for (const int32 IslandIndex : Members) {
        Out.FrondOfIsland[IslandIndex] = AddFrond(
            Islands.BasePosition[IslandIndex],
            Islands.TipPosition.IsValidIndex(IslandIndex)
                ? Islands.TipPosition[IslandIndex]
                : Islands.BasePosition[IslandIndex],
            Islands.Direction[IslandIndex]);
      }
    }
  }

  // 4) 每个风单元的沿轴最大投影（权重 0..1 的归一化尺度）。
  for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
    const int32 IslandIndex = Islands.IslandOfVertex[VertexIndex];
    const int32 FrondIndex =
        Out.FrondOfIsland.IsValidIndex(IslandIndex) ? Out.FrondOfIsland[IslandIndex]
                                                    : INDEX_NONE;
    if (!Out.BasePosition.IsValidIndex(FrondIndex)) {
      continue;
    }
    const float Projection = FVector3f::DotProduct(
        Positions[FVertexID(VertexIndex)] - Out.BasePosition[FrondIndex],
        Out.Direction[FrondIndex]);
    Out.MaxProjection[FrondIndex] =
        FMath::Max(Out.MaxProjection[FrondIndex], Projection);
  }
  return Out.Num() > 0;
}

// 裁切（_OPAQUE）植被导出：同目录的未裁切 FBX 就是原始卡片来源
// （SM_x_01_OPAQUE.fbx -> SM_x_01.fbx）。找不到时返回空串，调用方回退到碎片级推导。
static FString ResolveOpaquePlantWindReferenceFile(const FString &CutSourceFile) {
  if (CutSourceFile.IsEmpty()) {
    return FString();
  }
  const FString Stem = FPaths::GetBaseFilename(CutSourceFile);
  if (!Stem.ToUpper().EndsWith(TEXT("OPAQUE"))) {
    return FString();
  }
  FString Trimmed = Stem.LeftChop(6);  // 去掉 OPAQUE
  while (!Trimmed.IsEmpty() &&
         (Trimmed.EndsWith(TEXT("_")) || Trimmed.EndsWith(TEXT("-")) ||
          Trimmed.EndsWith(TEXT(".")))) {
    Trimmed.LeftChopInline(1);
  }
  if (Trimmed.IsEmpty()) {
    return FString();
  }
  FString Extension = FPaths::GetExtension(CutSourceFile, /*bIncludeDot=*/true);
  if (Extension.IsEmpty()) {
    Extension = TEXT(".fbx");
  }
  const FString Candidate =
      FPaths::GetPath(CutSourceFile) / (Trimmed + Extension);
  return FPaths::FileExists(Candidate) ? Candidate : FString();
}

// 合成风参考：从未裁切的原始卡片网格推导卡片参数与最近点查询结构。
// 只有裁切（_OPAQUE）网格需要它——Masked 网格自身的连通片就是卡片。
using AssetHivePlantWind::FHerbWindAxis;
using AssetHivePlantWind::FHerbWindBinding;

struct FPlantWindCardReference {
  TArray<FHerbWindBinding> LayerBindings;
  TOptional<bool> bAssetUsesBranch2;
  bool bFromLayerFile = false;
  const FMeshDescription* OriginalDescription = nullptr;
  float LayerPrecisionWeldEpsilon = 0.f;
  TArray<AssetHivePlantWind::FPlantWindCard> Cards;
  AssetHivePlantWind::FPlantWindCardSurface Surface;
  // SpeedTree branch1 权重按整簇高度归一化（ST9 实测）。不透明裁切网格只剩上部叶片，
  // 自身包围盒会丢掉根部高度，必须沿用来源（未裁切）网格的 MeshMin/MeshMax。
  FVector3f MeshMin = FVector3f::ZeroVector;
  FVector3f MeshMax = FVector3f::ZeroVector;
  // Fern 结构簇之间的结构邻接（卡片索引对）。不透明裁切网格的风属性取自来源结构簇（卡片），
  // 因此裁切网格的 F5 焊接也必须以「卡片」为风单元，并用这套来源结构对判定无条件焊接接缝；
  // 否则裁切网格自身的 F1–F6 结构与来源属性错位，茎秆-子叶等铰接处在高权重区漏焊（branch1 拉扯）。
  TSet<uint64> StructuralCardPairs;

  bool IsValid() const { return Cards.Num() > 0 && Surface.IsValid(); }

  void Reset() {
    Cards.Reset();
    LayerBindings.Reset();
    bAssetUsesBranch2.Reset();
    bFromLayerFile=false;
    OriginalDescription=nullptr;
    LayerPrecisionWeldEpsilon=0.f;
    StructuralCardPairs.Reset();
    Surface = AssetHivePlantWind::FPlantWindCardSurface();
    MeshMin = FVector3f::ZeroVector;
    MeshMax = FVector3f::ZeroVector;
  }
};

// A coarse LOD can widen a transparent card's basal edge beyond the source
// root sphere. Its two corner weights must still interpolate to zero at the
// original, measured root. Only an exact source boundary, UV and 3D witness
// on the same wind card can constrain the corresponding transverse LOD edge.
static TSet<int32> PlantWindFixedLodRootEdgeCorners(
    const FMeshDescription& Mesh, const FPlantWindCardReference& Reference,
    const TArray<int32>& SourceCardByInstance) {
  TSet<int32> Fixed;
  const auto& Surface=Reference.Surface;
  if (!Reference.bFromLayerFile || Reference.LayerBindings.IsEmpty() ||
      Surface.TriangleUVs.Num()!=Surface.TriangleIndices.Num()) return Fixed;
  if (!Reference.LayerBindings.ContainsByPredicate([](const FHerbWindBinding& B) {
        return B.RootOuter>0.f && B.RootInner>0.f;
      })) return Fixed;
  const auto EdgeKey=[](uint32 A,uint32 B) {
    return (uint64(FMath::Min(A,B))<<32)|uint64(FMath::Max(A,B));
  };
  TMap<uint64,int32> SourceEdgeCounts;
  for (int32 T=0; T<Surface.NumTriangles(); ++T) {
    for (int32 K=0; K<3; ++K)
      ++SourceEdgeCounts.FindOrAdd(EdgeKey(Surface.TriangleIndices[T*3+K],
          Surface.TriangleIndices[T*3+(K+1)%3]));
  }
  const float PositionTolerance=FMath::Max(.001f,Surface.GetDiagonal()*1.e-5f);
  TMap<int32,TArray<FVector2f>> RootUVByCard;
  for (int32 T=0; T<Surface.NumTriangles(); ++T) {
    const int32 Card=Surface.CardOfTriangle[T];
    if (!Reference.LayerBindings.IsValidIndex(Card)) continue;
    const auto& B=Reference.LayerBindings[Card];
    if (B.RootOuter<=0.f || B.RootInner<=0.f) continue;
    for (int32 K=0; K<3; ++K) {
      const uint32 A=Surface.TriangleIndices[T*3+K];
      const uint32 C=Surface.TriangleIndices[T*3+(K+1)%3];
      if (SourceEdgeCounts.FindRef(EdgeKey(A,C))!=1) continue;
      const auto P=Surface.Positions[A]; const auto Q=Surface.Positions[C];
      if (FVector3f::Dist(P,B.RootContact)>B.RootInner ||
          FVector3f::Dist(Q,B.RootContact)>B.RootInner) continue;
      const auto Delta=Q-P;
      if (Delta.SizeSquared()<1.e-12f) continue;
      const float Along=FVector3f::DotProduct(B.RootContact-P,Delta)/Delta.SizeSquared();
      if (Along<0.f || Along>1.f || FVector3f::Dist(P+Along*Delta,B.RootContact)>PositionTolerance) continue;
      RootUVByCard.FindOrAdd(Card).AddUnique(FMath::Lerp(Surface.TriangleUVs[T*3+K],
          Surface.TriangleUVs[T*3+(K+1)%3],Along));
    }
  }
  if (RootUVByCard.IsEmpty()) return Fixed;
  const FStaticMeshConstAttributes Attributes(Mesh);
  const auto Positions=Attributes.GetVertexPositions();
  const auto UVs=Attributes.GetVertexInstanceUVs();
  if (UVs.GetNumChannels()<1) return Fixed;
  TMap<FIntVector,int32> TargetEdgeCounts;
  const auto VisitEdges=[&](auto&& Visit) {
    for (const auto T : Mesh.Triangles().GetElementIDs()) {
      const auto Corners=Mesh.GetTriangleVertexInstances(T);
      for (int32 K=0; K<3; ++K) {
        const auto A=Corners[K]; const auto C=Corners[(K+1)%3];
        if (!SourceCardByInstance.IsValidIndex(A.GetValue()) ||
            !SourceCardByInstance.IsValidIndex(C.GetValue())) continue;
        const int32 Card=SourceCardByInstance[A.GetValue()];
        if (Card!=SourceCardByInstance[C.GetValue()] || !RootUVByCard.Contains(Card)) continue;
        const int32 VA=Mesh.GetVertexInstanceVertex(A).GetValue();
        const int32 VC=Mesh.GetVertexInstanceVertex(C).GetValue();
        Visit(A,C,Card,FIntVector(FMath::Min(VA,VC),FMath::Max(VA,VC),Card));
      }
    }
  };
  VisitEdges([&](FVertexInstanceID A,FVertexInstanceID C,int32 Card,const FIntVector& Key) {
    ++TargetEdgeCounts.FindOrAdd(Key);
  });
  VisitEdges([&](FVertexInstanceID A,FVertexInstanceID C,int32 Card,const FIntVector& Key) {
    if (TargetEdgeCounts.FindRef(Key)!=1) return;
    const auto& B=Reference.LayerBindings[Card];
    const auto P=Positions[Mesh.GetVertexInstanceVertex(A)];
    const auto Delta=Positions[Mesh.GetVertexInstanceVertex(C)]-P;
    const auto U=UVs.Get(A,0); const auto UVDelta=UVs.Get(C,0)-U;
    if (Delta.SizeSquared()<1.e-12f || UVDelta.SizeSquared()<1.e-12f) return;
    // A growing side edge must retain its moving tip.
    if (FMath::Abs(FVector3f::DotProduct(Delta.GetSafeNormal(),B.Primary.Delta().GetSafeNormal()))>.25f) return;
    const float Along=FVector3f::DotProduct(B.RootContact-P,Delta)/Delta.SizeSquared();
    if (Along<0.f || Along>1.f || FVector3f::Dist(P+Along*Delta,B.RootContact)>PositionTolerance) return;
    for (const auto RootUV : RootUVByCard.FindChecked(Card)) {
      const float UVAlong=FVector2f::DotProduct(RootUV-U,UVDelta)/UVDelta.SizeSquared();
      if (UVAlong<0.f || UVAlong>1.f || FMath::Abs(UVAlong-Along)>.001f ||
          FVector2f::Distance(U+UVAlong*UVDelta,RootUV)>1.e-5f) continue;
      if (Along<1.f-1.e-4f) Fixed.Add(A.GetValue());
      if (Along>1.e-4f) Fixed.Add(C.GetValue());
    }
  });
  return Fixed;
}

// 裁切网格与原始卡片必须处于同一局部空间与缩放：包围盒对角线出现数量级差异时放弃参考
// （单位/缩放不一致会让最近点匹配选到错误的卡片）。
static bool IsPlantWindCardReferenceScaleCompatible(
    const UStaticMesh &TargetMesh,
    const FPlantWindCardReference &Reference) {
  if (!Reference.IsValid()) {
    return false;
  }
  const FBox TargetBounds = TargetMesh.GetBoundingBox();
  const float TargetDiagonal = static_cast<float>(TargetBounds.GetSize().Size());
  const float ReferenceDiagonal = Reference.Surface.GetDiagonal();
  if (TargetDiagonal <= KINDA_SMALL_NUMBER ||
      ReferenceDiagonal <= KINDA_SMALL_NUMBER) {
    return false;
  }
  const float Ratio = ReferenceDiagonal / TargetDiagonal;
  return Ratio >= 0.4f && Ratio <= 2.5f;
}

// v8?2026-10-07???? FBX ????????
// Blender / three.js ????????? FBX?_OPAQUE?? GlobalSettings ??
// ???? FBX ???FrontAxisSign / CoordAxisSign ????UE ???????
// ???????????? 180???? UV0 ??? 100% ??????????
// ??????????????????????????? / ???
// ????UV0 ?????????? 0?/90?/180?/270? ????????????
// ????????????? > 0.5cm??????????< 0.5cm ? < 50%?
// ??????????????? UV ???????
static FVector3f RotatePlantWindYaw(const FVector3f &Value, float Degrees) {
  const float Radians = FMath::DegreesToRadians(Degrees);
  const float CosValue = FMath::Cos(Radians);
  const float SinValue = FMath::Sin(Radians);
  return FVector3f(CosValue * Value.X - SinValue * Value.Y,
                   SinValue * Value.X + CosValue * Value.Y, Value.Z);
}

static float NormalizePlantWindCardReferenceYaw(
    FMeshDescription &CutMesh, FPlantWindCardReference &Reference) {
  if (!Reference.IsValid() || Reference.Surface.Positions.Num() == 0) {
    return 0.0f;
  }
  FStaticMeshAttributes Attributes(CutMesh);
  Attributes.Register(true);
  TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
  TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
  if (UVs.GetNumChannels() < 1) {
    return 0.0f;
  }
  const int32 VertexInstanceCount = CutMesh.VertexInstances().Num();
  if (VertexInstanceCount == 0) {
    return 0.0f;
  }
  constexpr int32 SampleTarget = 3000;
  const int32 SampleStride = FMath::Max(1, VertexInstanceCount / SampleTarget);
  constexpr int32 YawCount = 4;
  const float YawDegrees[YawCount] = {0.0f, 90.0f, 180.0f, 270.0f};
  double DistanceSum[YawCount] = {0.0, 0.0, 0.0, 0.0};
  int32 DistanceSamples[YawCount] = {0, 0, 0, 0};
  for (int32 InstanceIndex = 0; InstanceIndex < VertexInstanceCount;
       InstanceIndex += SampleStride) {
    const FVertexInstanceID InstanceID(InstanceIndex);
    const FVertexID VertexID = CutMesh.GetVertexInstanceVertex(InstanceID);
    const FVector3f Position = Positions[VertexID];
    const FVector2f UV = UVs.Get(InstanceID, 0);
    for (int32 YawIndex = 0; YawIndex < YawCount; ++YawIndex) {
      // ????? -? ????????? +??????????????????
      const FVector3f Query = RotatePlantWindYaw(Position, -YawDegrees[YawIndex]);
      float Distance = 0.0f;
      if (Reference.Surface.FindCardByUV(UV, Query, Distance) != INDEX_NONE) {
        DistanceSum[YawIndex] += Distance;
        DistanceSamples[YawIndex] += 1;
      }
    }
  }
  for (int32 YawIndex = 0; YawIndex < YawCount; ++YawIndex) {
    if (DistanceSamples[YawIndex] <= 0) {
      return 0.0f;
    }
  }
  int32 BestYawIndex = 0;
  double BestMean = DistanceSum[0] / DistanceSamples[0];
  const double IdentityMean = BestMean;
  for (int32 YawIndex = 1; YawIndex < YawCount; ++YawIndex) {
    const double Mean = DistanceSum[YawIndex] / DistanceSamples[YawIndex];
    if (Mean < BestMean) {
      BestMean = Mean;
      BestYawIndex = YawIndex;
    }
  }
  if (BestYawIndex == 0) {
    if (IdentityMean > 0.5) {
      // ????????????????????????????
      UE_LOG(LogTemp, Warning,
             TEXT("AssetHive import: ????? FBX ????? UV0 ?????? %.3f cm?????????????????"),
             static_cast<float>(IdentityMean));
    }
    return 0.0f;
  }
  if (IdentityMean <= 0.5 || BestMean >= 0.5 || BestMean >= IdentityMean * 0.5) {
    return 0.0f;
  }
  const float AppliedYaw = YawDegrees[BestYawIndex];
  for (FVector3f &Position : Reference.Surface.Positions) {
    Position = RotatePlantWindYaw(Position, AppliedYaw);
  }
  for (AssetHivePlantWind::FPlantWindCard &Card : Reference.Cards) {
    Card.BasePosition = RotatePlantWindYaw(Card.BasePosition, AppliedYaw);
    Card.WindPosition = RotatePlantWindYaw(Card.WindPosition, AppliedYaw);
    Card.Direction = RotatePlantWindYaw(Card.Direction, AppliedYaw);
    Card.SupportBase = RotatePlantWindYaw(Card.SupportBase, AppliedYaw);
    Card.SupportDirection = RotatePlantWindYaw(Card.SupportDirection, AppliedYaw);
  }
  for (auto& B : Reference.LayerBindings) {
    if (B.RootOuter > 0.f) B.RootContact = RotatePlantWindYaw(B.RootContact, AppliedYaw);
    for (auto* A : {&B.Primary,&B.Secondary,&B.Blade}) {
      A->Base=RotatePlantWindYaw(A->Base,AppliedYaw); A->Tip=RotatePlantWindYaw(A->Tip,AppliedYaw);
    }
  }
  Reference.Surface.BuildGrid();
  Reference.MeshMin = Reference.Surface.BoundsMin;
  Reference.MeshMax = Reference.Surface.BoundsMax;
  return AppliedYaw;
}

// Open tubular internodes have two disconnected boundary rings. Real rings
// distinguish a rooted stem from a long leaf strip even on split FBX seams.
static TArray<bool> FindHerbStemTubes(const FMeshDescription& Mesh,
    const FPlantWindIslandParameters& Islands, TArray<FHerbWindAxis>& Axes) {
  const auto Positions = FStaticMeshConstAttributes(Mesh).GetVertexPositions();
  TMap<FVector3f,int32> Representative;
  TArray<int32> Welded;
  Welded.SetNumUninitialized(Mesh.Vertices().Num());
  for (const FVertexID V : Mesh.Vertices().GetElementIDs()) {
    Welded[V.GetValue()] = Representative.FindOrAdd(Positions[V], V.GetValue());
  }
  TArray<TMap<uint64,int32>> Incidence;
  Incidence.SetNum(Axes.Num());
  for (const FTriangleID T : Mesh.Triangles().GetElementIDs()) {
    const auto V = Mesh.GetTriangleVertices(T);
    auto& Edges = Incidence[Islands.IslandOfVertex[V[0].GetValue()]];
    for (int32 I = 0; I < 3; ++I) {
      const int32 A = Welded[V[I].GetValue()], B = Welded[V[(I+1)%3].GetValue()];
      if (A != B) ++Edges.FindOrAdd((uint64(FMath::Min(A,B)) << 32) | uint32(FMath::Max(A,B)));
    }
  }
  TArray<bool> Tube;
  Tube.Init(false, Axes.Num());
  for (int32 I = 0; I < Axes.Num(); ++I) {
    TMap<int32,TArray<int32>> Rim;
    for (const auto& E : Incidence[I]) {
      if (E.Value != 1) continue;
      const int32 A = int32(E.Key >> 32), B = int32(uint32(E.Key));
      Rim.FindOrAdd(A).Add(B); Rim.FindOrAdd(B).Add(A);
    }
    if (Rim.Num() < 6) continue;
    TArray<FVector3f> Centers;
    float Radius = 0.f;
    TSet<int32> Visited;
    for (const auto& Start : Rim) {
      if (Visited.Contains(Start.Key)) continue;
      TArray<int32> Ring{Start.Key}; Visited.Add(Start.Key);
      FVector3f Center = FVector3f::ZeroVector;
      bool bClosed = true;
      for (int32 K = 0; K < Ring.Num(); ++K) {
        Center += Positions[FVertexID(Ring[K])];
        const auto& Adjacent = Rim.FindChecked(Ring[K]);
        bClosed &= Adjacent.Num() == 2;
        for (int32 Next : Adjacent) if (!Visited.Contains(Next)) {
          Visited.Add(Next); Ring.Add(Next);
        }
      }
      if (!bClosed || Ring.Num() < 3) { Centers.Reset(); break; }
      Center /= float(Ring.Num());
      for (int32 V : Ring) Radius = FMath::Max(Radius,FVector3f::Dist(Center, Positions[FVertexID(V)]));
      Centers.Add(Center);
      if (Centers.Num() > 2) break;
    }
    if (Centers.Num() != 2 || FVector3f::Dist(Centers[0],Centers[1]) <= 3.f * Radius) continue;
    if (Centers[0].Z > Centers[1].Z) Swap(Centers[0],Centers[1]);
    Tube[I] = true; Axes[I] = {Centers[0],Centers[1]};
  }
  return Tube;
}

// A long card is a branch only with attachment evidence along its length.
// Two skins of the same twig use one axis. Crossings away from an endpoint
// do not create parent links. All length tolerances scale with the source mesh.
static void BindHerbWindHierarchy(const FMeshDescription& Mesh,
    const FPlantWindIslandParameters& Islands, TArray<FHerbWindBinding>& Bindings) {
  const int32 Count = Islands.Num();
  TArray<FHerbWindAxis> Pieces;
  Pieces.SetNum(Count);
  const auto Positions = FStaticMeshConstAttributes(Mesh).GetVertexPositions();
  TArray<float> Low, High;
  Low.Init(MAX_flt,Count); High.Init(-MAX_flt,Count);
  for (const FVertexID V : Mesh.Vertices().GetElementIDs()) {
    const int32 I = Islands.IslandOfVertex[V.GetValue()];
    const float T = FVector3f::DotProduct(Positions[V] - Islands.BasePosition[I],Islands.Direction[I]);
    Low[I] = FMath::Min(Low[I],T); High[I] = FMath::Max(High[I],T);
  }
  for (int32 I=0; I<Count; ++I) {
    Pieces[I] = {Islands.BasePosition[I] + Low[I]*Islands.Direction[I],
                 Islands.BasePosition[I] + High[I]*Islands.Direction[I]};
  }
  const auto Tubes = FindHerbStemTubes(Mesh,Islands,Pieces);
  const float Height = FMath::Max(Islands.MeshMax.Z-Islands.MeshMin.Z, .01f);
  const float Contact = .038f * Height;
  TMap<FIntVector,TArray<int32>> BaseCells;
  const auto Cell = [Contact](const FVector3f& P) {
    return FIntVector(FMath::FloorToInt(P.X/Contact),FMath::FloorToInt(P.Y/Contact),FMath::FloorToInt(P.Z/Contact));
  };
  for (int32 I=0; I<Count; ++I) BaseCells.FindOrAdd(Cell(Pieces[I].Base)).Add(I);
  const auto CarriesChildren = [&](int32 I) {
    const auto& A = Pieces[I];
    // Require evidence at two separate stations. Coincident front/back skins
    // of a single leaf count as only one attachment.
    float First = 1.f, Last = 0.f;
    const int32 Steps = FMath::Max(1,FMath::CeilToInt(A.Length()/Contact));
    for (int32 S=0; S<=Steps; ++S) {
      const FIntVector C=Cell(FMath::Lerp(A.Base,A.Tip,float(S)/Steps));
      for (int32 X=-1; X<=1; ++X) for (int32 Y=-1; Y<=1; ++Y) for (int32 Z=-1; Z<=1; ++Z) {
        const auto* Bucket = BaseCells.Find(C+FIntVector(X,Y,Z));
        if (!Bucket) continue;
        for (int32 J : *Bucket) {
          if (J==I || Pieces[J].Length() > .8f*A.Length()) continue;
          const float T=A.Along(Pieces[J].Base);
          if (T<.12f || A.Distance(Pieces[J].Base)>Contact) continue;
          First=FMath::Min(First,T); Last=FMath::Max(Last,T);
          if (Last-First>.16f) return true;
        }
      }
    }
    return false;
  };
  TArray<FHerbWindAxis> Main, Side;
  TArray<int32> MainOf, SideOf, SideParent;
  MainOf.Init(INDEX_NONE,Count); SideOf.Init(INDEX_NONE,Count);
  const float RootZ = Islands.MeshMin.Z + .035f*Height;
  for (int32 I=0; I<Count; ++I) {
    if (Tubes[I] && Pieces[I].Base.Z<=RootZ && Pieces[I].Length()>=.11f*Height)
      MainOf[I]=Main.Add(Pieces[I]);
  }
  if (Main.IsEmpty()) {
    // Some card-only herbs have no closed stem rings. A rooted supporting
    // strip is a valid replacement only if it really carries other pieces.
    for (int32 I=0; I<Count; ++I) {
      const auto& A=Pieces[I];
      if (A.Base.Z>RootZ || A.Length()<.18f*Height || !CarriesChildren(I)) continue;
      int32 Owner=Main.IndexOfByPredicate([&](const FHerbWindAxis& B) {
        return FVector3f::Dist(A.Base,B.Base)<Contact && FVector3f::Dist(A.Tip,B.Tip)<Contact;
      });
      MainOf[I]=Owner==INDEX_NONE ? Main.Add(A) : Owner;
    }
  }
  for (int32 M=0; M<Main.Num(); ++M) {
    // Follow the same stem through its successive cut rings.
    auto Last=Main[M];
    for (;;) {
      int32 Next=INDEX_NONE; float Best=.045f*Height;
      for (int32 I=0; I<Count; ++I) {
        const auto& A=Pieces[I];
        if (!Tubes[I] || MainOf[I]!=INDEX_NONE || A.Length()<.07f*Height ||
            FVector3f::DotProduct(A.Delta().GetSafeNormal(),Last.Delta().GetSafeNormal())<.72f) continue;
        const float D=FVector3f::Dist(Last.Tip,A.Base);
        if (D<Best) { Best=D; Next=I; }
      }
      if (Next==INDEX_NONE) break;
      MainOf[Next]=M; Last=Pieces[Next]; Main[M].Tip=Last.Tip;
    }
  }
  const auto Closest = [](const TArray<FHerbWindAxis>& Axes,const FVector3f& P,float& Distance) {
    int32 Best=INDEX_NONE; Distance=MAX_flt;
    for (int32 I=0; I<Axes.Num(); ++I) {
      const float D=Axes[I].Distance(P);
      if (D<Distance) { Best=I; Distance=D; }
    }
    return Best;
  };
  // Process inward-to-outward so an outer twig can inherit its parent's
  // primary owner even if a neighbouring stem crosses the crown.
  TArray<int32> Order;
  for (int32 I=0; I<Count; ++I) Order.Add(I);
  Order.StableSort([&](int32 A,int32 B){ return Pieces[A].Base.Z < Pieces[B].Base.Z; });
  for (int32 I : Order) {
    auto A=Pieces[I];
    if (Main.IsEmpty() || MainOf[I]!=INDEX_NONE || A.Length()<.16f*Height || !CarriesChildren(I)) continue;
    float DM, DS; int32 M=Closest(Main,A.Base,DM), S=Closest(Side,A.Base,DS);
    const int32 Twin=Side.IndexOfByPredicate([&](const FHerbWindAxis& B){
      return FVector3f::Dist(A.Base,B.Base)<Contact*.55f && FVector3f::Dist(A.Tip,B.Tip)<Contact*.55f;
    });
    if (Twin!=INDEX_NONE) { SideOf[I]=Twin; continue; }
    if (DS<DM && S!=INDEX_NONE) M=SideParent[S];
    if (FMath::Min(DM,DS)>.15f*Height) continue;
    // A continuation remains on the existing branch's axis and phase.
    if (S!=INDEX_NONE && DS<DM && FVector3f::Dist(A.Base,Side[S].Tip)<Contact &&
        FVector3f::DotProduct(A.Delta().GetSafeNormal(),Side[S].Delta().GetSafeNormal())>.8f) {
      SideOf[I]=S; Side[S].Tip=A.Tip; continue;
    }
    SideOf[I]=Side.Add(A); SideParent.Add(M);
  }
  Bindings.SetNum(Count);
  int32 Terminals=0, Unbound=0;
  for (int32 I=0; I<Count; ++I) {
    auto& B=Bindings[I]; B.Blade=Pieces[I];
    int32 M=MainOf[I], S=SideOf[I];
    if (M!=INDEX_NONE) { B.Primary=Main[M]; B.PrimaryAttachment=-1.f; continue; }
    if (S==INDEX_NONE) {
      // A drooping leaf's attachment can be higher than its free end.
      float MD,SD,MT,ST;
      M=Closest(Main,B.Blade.Base,MD); S=Closest(Side,B.Blade.Base,SD);
      const int32 OtherMain=Closest(Main,B.Blade.Tip,MT), OtherSide=Closest(Side,B.Blade.Tip,ST);
      if (FMath::Min(MT,ST)+Contact*.15f<FMath::Min(MD,SD)) {
        Swap(B.Blade.Base,B.Blade.Tip); M=OtherMain; S=OtherSide; MD=MT; SD=ST;
      }
      if (FMath::Min(MD,SD)>.18f*Height) { M=S=INDEX_NONE; ++Unbound; }
      else if (MD<=SD) S=INDEX_NONE;
      B.bTerminal=!Tubes[I]; Terminals+=B.bTerminal;
    }
    if (S!=INDEX_NONE) {
      M=SideParent[S]; B.Secondary=Side[S];
      B.SecondaryAttachment=SideOf[I]!=INDEX_NONE ? -1.f : Side[S].Along(B.Blade.Base);
      B.PrimaryAttachment=Main[M].Along(Side[S].Base);
    } else if (M!=INDEX_NONE) B.PrimaryAttachment=Main[M].Along(B.Blade.Base);
    if (M!=INDEX_NONE) B.Primary=Main[M];
  }
  UE_LOG(LogTemp,Display,TEXT("AssetHive herb hierarchy: %d islands, %d primary stems, %d secondary axes, %d terminal cards, %d without a nearby support"),
         Count,Main.Num(),Side.Num(),Terminals,Unbound);
}

// A sidecar describes welded source islands in normalized, UE-local LOD0 space.
// Match by geometry rather than FBX element order. Reordered polygons and split
// vertex instances do not change the binding; ambiguous or stale files fail.
static bool ReadPlantLayerBindings(const FJsonObject& Variant,const FMeshDescription& Mesh,
    const FPlantWindIslandParameters& Islands,TArray<FHerbWindBinding>& Result,FString& Error,
    const FString& LayerDirectory, float PrecisionWeldEpsilon = 0.f) {
  const TArray<TSharedPtr<FJsonValue>> *Rows=nullptr, *Chunks=nullptr;
  const bool bInline=Variant.TryGetArrayField(TEXT("bindings"),Rows);
  int32 RowCount=bInline ? Rows->Num() : -1;
  if (!bInline && (!Variant.TryGetArrayField(TEXT("bindingChunks"),Chunks) ||
      !Variant.TryGetNumberField(TEXT("bindingCount"),RowCount) || LayerDirectory.IsEmpty())) {
    Error=TEXT("missing hierarchy rows or chunk location"); return false;
  }
  // FBX can retain unused control points. Their isolated rows have no corner
  // payload, and float conversion can merge or remove them independently of
  // the actual photographed surfaces. Match every real surface one-to-one;
  // only explicitly declared, disabled noSurface rows may be omitted.
  int32 DeclaredNoSurface=0;
  const TSharedPtr<FJsonObject>* CountsObject=nullptr;
  if (Variant.TryGetObjectField(TEXT("counts"),CountsObject) && CountsObject && CountsObject->IsValid()) {
    double Count=0.;
    if ((*CountsObject)->TryGetNumberField(TEXT("noSurfaceIslands"),Count)) {
      if (!FMath::IsFinite(Count) || Count<0. || Count>RowCount || Count!=FMath::FloorToDouble(Count)) {
        Error=TEXT("invalid no-surface hierarchy count"); return false;
      }
      DeclaredNoSurface=int32(Count);
    }
  }
  const bool bSurfaceOnly=DeclaredNoSurface>0;
  TBitArray<> HasSurface(false,Islands.Num());
  const auto SourcePositions=FStaticMeshConstAttributes(Mesh).GetVertexPositions();
  for (const FTriangleID Triangle : Mesh.Triangles().GetElementIDs()) {
    const auto Corners=Mesh.GetTriangleVertices(Triangle);
    if (Corners.Num()<3 || !PlantLayerSourceTriangleHasSurface(SourcePositions[Corners[0]],SourcePositions[Corners[1]],SourcePositions[Corners[2]])) continue;
    for (const FVertexID Vertex : Corners)
      HasSurface[Islands.IslandOfVertex[Vertex.GetValue()]]=true;
  }
  int32 SurfaceCount=0;
  for (int32 I=0; I<Islands.Num(); ++I) SurfaceCount+=HasSurface[I] ? 1 : 0;
  if (bSurfaceOnly && RowCount-DeclaredNoSurface!=SurfaceCount) {
    Error=FString::Printf(TEXT("source has %d surface islands, hierarchy declares %d"),
        SurfaceCount,RowCount-DeclaredNoSurface); return false;
  }
  if (!bSurfaceOnly && RowCount!=Islands.Num()) {
    Error=FString::Printf(TEXT("source has %d islands, hierarchy declares %d"), Islands.Num(), RowCount); return false;
  }
  const auto Pos=FStaticMeshConstAttributes(Mesh).GetVertexPositions();
  const FVector3f Size=Islands.MeshMax-Islands.MeshMin;
  const FVector3f SafeSize(FMath::Max(Size.X,.00001f),FMath::Max(Size.Y,.00001f),FMath::Max(Size.Z,.00001f));
  const bool bUseBounds=!bInline || (!Rows->IsEmpty() && (*Rows)[0]->AsObject() && (*Rows)[0]->AsObject()->HasField(TEXT("boundsCenter")));
  TArray<FBox3f> Bounds; Bounds.Init(FBox3f(ForceInit),Islands.Num());
  TArray<FVector3d> Sums; Sums.Init(FVector3d::ZeroVector,Islands.Num());
  TArray<int32> Counts; Counts.Init(0,Islands.Num());
  TSet<FVector3f> Seen;
  for (const FVertexID V : Mesh.Vertices().GetElementIDs()) {
    bool Duplicate=false; Seen.Add(Pos[V],&Duplicate);
    if (!Duplicate) {
      const int32 I=Islands.IslandOfVertex[V.GetValue()];
      Bounds[I]+=Pos[V]; Sums[I]+=FVector3d(Pos[V]); ++Counts[I];
    }
  }
  auto Vector = [](const TSharedPtr<FJsonValue>& Value,FVector3f& P) {
    const TArray<TSharedPtr<FJsonValue>>* A=nullptr;
    if (!Value || !Value->TryGetArray(A) || A->Num()!=3) return false;
    for (int32 K=0; K<3; ++K) {
      double N;
      if (!(*A)[K]->TryGetNumber(N) || !FMath::IsFinite(N) || N < -.15 || N > 1.15) return false;
      P[K]=float(N);
    }
    return true;
  };
  auto Cell=[](const FVector3f& P) {
    return FIntVector(FMath::FloorToInt(P.X*400),FMath::FloorToInt(P.Y*400),FMath::FloorToInt(P.Z*400));
  };
  TMultiMap<FIntVector,int32> Grid;
  TArray<FVector3f> Centers;
  for (int32 I=0; I<Counts.Num(); ++I) {
    if (Counts[I]==0) { Error=TEXT("empty island"); return false; }
    const auto P=bUseBounds ? Bounds[I].GetCenter() : FVector3f(Sums[I]/Counts[I]);
    const auto C=(P-Islands.MeshMin)/SafeSize;
    Centers.Add(C);
    if (!bSurfaceOnly || HasSurface[I]) Grid.Add(Cell(C),I);
  }
  const auto Axis=[&](const FJsonObject& Row,const TCHAR* Field,const TCHAR* Table,FHerbWindAxis& A) {
    A.bCantileverWeight=false;
    const auto* Value=Row.Values.Find(Field);
    if (!Value || !Value->IsValid()) return false;
    if ((*Value)->IsNull()) return true;
    auto V=*Value;
    if (V->Type==EJson::Number) {
      double Index;
      if (!V->TryGetNumber(Index) || !FMath::IsFinite(Index) || Index!=FMath::FloorToDouble(Index)) return false;
      if (Index==-1.) return true;
      const TArray<TSharedPtr<FJsonValue>>* Axes=nullptr;
      if (!Variant.TryGetArrayField(Table,Axes) || Index<0 || Index>=Axes->Num()) return false;
      V=(*Axes)[int32(Index)];
    }
    const TArray<TSharedPtr<FJsonValue>>* Points=nullptr;
    const TSharedPtr<FJsonObject>* AxisObject=nullptr;
    if (V->TryGetObject(AxisObject) && AxisObject && AxisObject->IsValid()) {
      const auto* Base=(*AxisObject)->Values.Find(TEXT("base"));
      const auto* Tip=(*AxisObject)->Values.Find(TEXT("tip"));
      if (!Base || !Tip || !Vector(*Base,A.Base) || !Vector(*Tip,A.Tip)) return false;
      if ((*AxisObject)->HasField(TEXT("weightProfile"))) {
        FString Profile;
        if (!(*AxisObject)->TryGetStringField(TEXT("weightProfile"),Profile) ||
            (Profile!=TEXT("smoothstep") && Profile!=TEXT("cantilever"))) return false;
        A.bCantileverWeight = Profile==TEXT("cantilever");
      }
    } else if (!V->TryGetArray(Points) || Points->Num()!=2 || !Vector((*Points)[0],A.Base) || !Vector((*Points)[1],A.Tip)) return false;
    A.Base=Islands.MeshMin+A.Base*Size; A.Tip=Islands.MeshMin+A.Tip*Size; return true;
  };
  Result.SetNum(Islands.Num()); TBitArray<> Matched(false,Islands.Num());
  int32 BoundCount=0, SkippedNoSurface=0;
  auto BindRows = [&](const TArray<TSharedPtr<FJsonValue>>& Batch) {
  for (const auto& Value : Batch) {
    ++BoundCount;
    const TSharedPtr<FJsonObject>* RowPtr=nullptr;
    if (!Value->TryGetObject(RowPtr) || !RowPtr || !RowPtr->IsValid()) { Error=TEXT("invalid binding row"); return false; }
    const auto& Row=**RowPtr;
    FString Method;
    if (bSurfaceOnly && Row.TryGetStringField(TEXT("attachMethod"),Method) && Method==TEXT("noSurface")) {
      bool Influence=true, Terminal=true;
      if (!Row.TryGetBoolField(TEXT("influence"),Influence) || Influence ||
          !Row.TryGetBoolField(TEXT("terminal"),Terminal) || Terminal) {
        Error=TEXT("non-surface hierarchy row carries active wind"); return false;
      }
      const TArray<TSharedPtr<FJsonValue>>* Layers=nullptr;
      if (!Row.TryGetArrayField(TEXT("layers"),Layers)) { Error=TEXT("non-surface row has no layers"); return false; }
      for (const auto& Layer : *Layers) {
        FString Name;
        if (!Layer->TryGetString(Name) || Name!=TEXT("Shared")) {
          Error=TEXT("non-surface row carries a local wind layer"); return false;
        }
      }
      ++SkippedNoSurface;
      continue;
    }
    const auto* Center=Row.Values.Find(bUseBounds ? TEXT("boundsCenter") : TEXT("center")); FVector3f C;
    if (!Center || !Vector(*Center,C)) { Error=TEXT("invalid island centroid"); return false; }
    int32 Best=INDEX_NONE; float D=.0025f*.0025f;
    const auto Key=Cell(C);
    for (int32 X=-1; X<=1; ++X) for (int32 Y=-1; Y<=1; ++Y) for (int32 Z=-1; Z<=1; ++Z) {
      const FIntVector BucketKey=Key+FIntVector(X,Y,Z);
      for (auto It=Grid.CreateConstKeyIterator(BucketKey); It; ++It) {
        const int32 I=It.Value(); const float Dist=FVector3f::DistSquared(Centers[I],C);
        if (!Matched[I] && Dist<D) { Best=I; D=Dist; }
      }
    }
    if (Best==INDEX_NONE) { Error=FString::Printf(TEXT("no original island matches centroid %s"),*C.ToString()); return false; }
    if (PrecisionWeldEpsilon > 0.f || bSurfaceOnly) {
      // 精度补焊后逐岛复核微米级中心误差，不能只靠数量相等接受错误归并。
      const FVector3f Delta=(Centers[Best]-C)*SafeSize;
      const FVector3f Limit=SafeSize*2e-6f+FVector3f(2.f*PrecisionWeldEpsilon);
      if (FMath::Abs(Delta.X)>Limit.X || FMath::Abs(Delta.Y)>Limit.Y || FMath::Abs(Delta.Z)>Limit.Z) {
        Error=TEXT("precision weld changes an original island bound"); return false;
      }
    }
    auto& B=Result[Best]; double W1,W2;
    bool Review=false, Influence=true;
    Row.TryGetBoolField(TEXT("review"),Review); Row.TryGetBoolField(TEXT("influence"),Influence);
    if (Review || !Influence) { Matched[Best]=true; continue; }
    if (!Axis(Row,TEXT("primary"),TEXT("primaryAxes"),B.Primary) ||
        !Axis(Row,TEXT("secondary"),TEXT("secondaryAxes"),B.Secondary) ||
        !Axis(Row,TEXT("blade"),TEXT("bladeAxes"),B.Blade) ||
        !Row.TryGetNumberField(TEXT("primaryAttachment"),W1) || !Row.TryGetNumberField(TEXT("secondaryAttachment"),W2) ||
        !Row.TryGetBoolField(TEXT("terminal"),B.bTerminal) ||
        !FMath::IsFinite(W1) || !FMath::IsFinite(W2) || W1 < -1. || W1 > 1. || W2 < -1. || W2 > 1.) {
      Error=TEXT("invalid parent, attachment or terminal binding"); return false;
    }
    B.PrimaryAttachment=B.Primary.Length()>SMALL_NUMBER ? float(W1) : 0.f;
    B.SecondaryAttachment=B.Secondary.Length()>SMALL_NUMBER ? float(W2) : 0.f;
    if (Row.HasField(TEXT("rootContact"))) {
      const TSharedPtr<FJsonObject>* Contact = nullptr;
      double Inner = 0., Outer = 0.;
      if (!Row.TryGetObjectField(TEXT("rootContact"), Contact) || !Contact || !Contact->IsValid() ||
          !(*Contact)->HasField(TEXT("center")) || !Vector((*Contact)->Values.FindChecked(TEXT("center")), B.RootContact) ||
          !(*Contact)->TryGetNumberField(TEXT("innerHeight"), Inner) || !(*Contact)->TryGetNumberField(TEXT("outerHeight"), Outer) ||
          !FMath::IsFinite(Inner) || !FMath::IsFinite(Outer) || Inner < 0. || Outer <= Inner) {
        Error = TEXT("invalid root contact"); return false;
      }
      B.RootContact = Islands.MeshMin + B.RootContact * Size;
      B.RootInner = float(Inner * Size.Z);
      B.RootOuter = float(Outer * Size.Z);
    }
    Matched[Best]=true;
  }
  return true;
  };
  if (bInline) {
    if (!BindRows(*Rows)) return false;
  } else for (const auto& Item : *Chunks) {
    FString Name, Text;
    TArray<TSharedPtr<FJsonValue>> Batch;
    if (!Item->TryGetString(Name) || Name!=FPaths::GetCleanFilename(Name) || Name.Contains(TEXT("..")) ||
        !Name.EndsWith(TEXT(".json")) || !FFileHelper::LoadFileToString(Text,*(LayerDirectory/TEXT("_layer_data")/Name)) ||
        !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text),Batch)) {
      Error=TEXT("invalid or missing hierarchy chunk: ")+Name; return false;
    }
    if (!BindRows(Batch)) return false;
  }
  if (BoundCount!=RowCount) { Error=TEXT("incomplete hierarchy chunks"); return false; }
  if (SkippedNoSurface!=DeclaredNoSurface) { Error=TEXT("incomplete no-surface hierarchy rows"); return false; }
  for (int32 I=0; I<Islands.Num(); ++I) {
    if ((!bSurfaceOnly || HasSurface[I]) && !Matched[I]) {
      Error=TEXT("an original surface island has no hierarchy binding"); return false;
    }
  }
  return true;
}

static bool BuildPlantWindCardReference(const UStaticMesh *ReferenceMesh,
                                        EPlantWindFrondMergeMode MergeMode,
                                        FPlantWindCardReference &Out,
                                        bool bWoodyHierarchy = false, bool bHerb = false,
                                        const FJsonObject* LayerVariant = nullptr,
                                        const FString& LayerDirectory = FString()) {
  Out.Cards.Reset();
  Out.LayerBindings.Reset();
  Out.OriginalDescription=nullptr;
  Out.LayerPrecisionWeldEpsilon=0.f;
  Out.bFromLayerFile = LayerVariant != nullptr;
  Out.Surface.Positions.Reset();
  Out.Surface.TriangleIndices.Reset();
  Out.Surface.CardOfTriangle.Reset();
  Out.Surface.TriangleGrid.Reset();
  Out.Surface.CoarseTriangleGrid.Reset();
  Out.Surface.TriangleUVs.Reset();
  Out.Surface.UVTriangleGrid.Reset();
  Out.StructuralCardPairs.Reset();
  if (!ReferenceMesh || ReferenceMesh->GetNumSourceModels() == 0) {
    return false;
  }
  FMeshDescription *Mesh = ReferenceMesh->GetMeshDescription(0);
  if (!Mesh) {
    return false;
  }
  FPlantWindIslandParameters IslandParameters;
  int32 ExpectedIslands=0;
  const TArray<TSharedPtr<FJsonValue>>* InlineRows=nullptr;
  if (LayerVariant) {
    if (LayerVariant->TryGetArrayField(TEXT("bindings"),InlineRows)) ExpectedIslands=InlineRows->Num();
    else LayerVariant->TryGetNumberField(TEXT("bindingCount"),ExpectedIslands);
  }
  if (!(Out.bFromLayerFile ? ComputePlantLayerSourceIslands(*Mesh,ExpectedIslands,IslandParameters,
          Out.LayerPrecisionWeldEpsilon) : ComputePlantWindIslands(*Mesh,IslandParameters))) {
    return false;
  }
  Out.MeshMin = IslandParameters.MeshMin;
  Out.MeshMax = IslandParameters.MeshMax;
  Out.OriginalDescription=Mesh;
  // Grass（frond 判定）/ Fern（接触连通簇）：卡片按 SpeedTree frond 规则构建——叶轴 + 其子叶
  // 合并成同一张卡（共享锚点/方向/沿轴权重场）。裁切碎片经 UV0 反查到卡后即取同一套参数。
  FPlantWindFrondParameters FrondParameters;
  // Fern（ConnectedCluster）用同一套 F1–F6 结构簇参数构建参考卡片，保证裁切网格映射回卡片后
  // 的锚点/方向/权重场与源网格一致。
  FPlantWindFernStructure FernStructure;
  const bool bHasFronds =
      MergeMode != EPlantWindFrondMergeMode::None &&
      ComputePlantWindFronds(*Mesh, IslandParameters, MergeMode, FrondParameters,
                             &FernStructure) &&
      FrondParameters.Num() > 0;
  FStaticMeshAttributes Attributes(*Mesh);
  Attributes.Register(true);
  TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
  TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
  const bool bHasUV0 = UVs.GetNumChannels() > 0;
  const int32 VertexCount = Mesh->Vertices().Num();
  const int32 CardCount = bHasFronds ? FrondParameters.Num() : IslandParameters.Num();
  Out.Cards.SetNum(CardCount);
  FPlantWindFrondParameters Supports;
  if (LayerVariant) {
    FString Error;
    if (bHasFronds || !ReadPlantLayerBindings(*LayerVariant,*Mesh,IslandParameters,Out.LayerBindings,Error,LayerDirectory,
        Out.LayerPrecisionWeldEpsilon)) {
      UE_LOG(LogTemp,Error,TEXT("AssetHive hierarchy rejected: %s"),*Error);
      Out.Reset(); return false;
    }
    if (Out.LayerPrecisionWeldEpsilon > 0.f)
      UE_LOG(LogTemp,Display,TEXT("AssetHive hierarchy %s: restored %d islands with %.7f cm float precision weld"),
          *ReferenceMesh->GetName(),IslandParameters.Num(),Out.LayerPrecisionWeldEpsilon);
  } else if (bHerb) BindHerbWindHierarchy(*Mesh,IslandParameters,Out.LayerBindings);
  else if (bWoodyHierarchy) {
    ComputePlantWindFronds(*Mesh, IslandParameters, EPlantWindFrondMergeMode::ConnectedCluster, Supports);
  }
  for (int32 CardIndex = 0; CardIndex < CardCount; ++CardIndex) {
    AssetHivePlantWind::FPlantWindCard &Card = Out.Cards[CardIndex];
    if (bHasFronds) {
      Card.BasePosition = FrondParameters.BasePosition[CardIndex];
      Card.WindPosition =
          FrondParameters.TipPosition.IsValidIndex(CardIndex)
              ? FrondParameters.TipPosition[CardIndex]
              : FrondParameters.BasePosition[CardIndex];
      Card.Direction = FrondParameters.Direction[CardIndex];
      Card.MaxProjection = FrondParameters.MaxProjection[CardIndex];
    } else {
      Card.BasePosition = IslandParameters.BasePosition[CardIndex];
      Card.WindPosition =
          IslandParameters.TipPosition.IsValidIndex(CardIndex)
              ? IslandParameters.TipPosition[CardIndex]
              : IslandParameters.BasePosition[CardIndex];
      Card.Direction = IslandParameters.Direction[CardIndex];
      Card.MaxProjection = IslandParameters.MaxProjection[CardIndex];
    }
    const int32 Support = Supports.FrondOfIsland.IsValidIndex(CardIndex)
                              ? Supports.FrondOfIsland[CardIndex] : INDEX_NONE;
    Card.SupportBase = Supports.BasePosition.IsValidIndex(Support) ? Supports.BasePosition[Support] : Card.BasePosition;
    Card.SupportDirection = Supports.Direction.IsValidIndex(Support) ? Supports.Direction[Support] : Card.Direction;
    Card.SupportSpan = Supports.MaxProjection.IsValidIndex(Support) ? Supports.MaxProjection[Support] : Card.MaxProjection;
  }
  // 来源结构簇（= 卡片）之间的结构邻接：裁切网格按卡片作 wind unit 时复用这套「必焊」集合。
  Out.StructuralCardPairs.Reset();
  if (bHasFronds) {
    Out.StructuralCardPairs.Reserve(FernStructure.StructuralClusterPairs.Num());
    for (const uint64 PairKey : FernStructure.StructuralClusterPairs) {
      Out.StructuralCardPairs.Add(PairKey);
    }
  }
  Out.Surface.Positions.SetNumUninitialized(VertexCount);
  for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
    Out.Surface.Positions[VertexIndex] = Positions[FVertexID(VertexIndex)];
  }
  Out.Surface.TriangleIndices.Reserve(Mesh->Triangles().Num() * 3);
  Out.Surface.CardOfTriangle.Reserve(Mesh->Triangles().Num());
  for (const FTriangleID TriangleID : Mesh->Triangles().GetElementIDs()) {
    const TArrayView<const FVertexID> Corners =
        Mesh->GetTriangleVertices(TriangleID);
    if (Corners.Num() < 3) {
      continue;
    }
    if (LayerVariant && !PlantLayerSourceTriangleHasSurface(Positions[Corners[0]],Positions[Corners[1]],Positions[Corners[2]])) {
      continue;
    }
    for (int32 Corner = 0; Corner < 3; ++Corner) {
      Out.Surface.TriangleIndices.Add(
          static_cast<uint32>(Corners[Corner].GetValue()));
    }
    const int32 CornerIsland =
        IslandParameters.IslandOfVertex[Corners[0].GetValue()];
    Out.Surface.CardOfTriangle.Add(
        bHasFronds && FrondParameters.FrondOfIsland.IsValidIndex(CornerIsland)
            ? FrondParameters.FrondOfIsland[CornerIsland]
            : CornerIsland);
    if (bHasUV0) {
      const TArrayView<const FVertexInstanceID> CornersInstances =
          Mesh->GetTriangleVertexInstances(TriangleID);
      if (CornersInstances.Num() >= 3) {
        for (int32 Corner = 0; Corner < 3; ++Corner) {
          Out.Surface.TriangleUVs.Add(UVs.Get(CornersInstances[Corner], 0));
        }
      }
    }
  }
  if (Out.Surface.TriangleUVs.Num() != Out.Surface.CardOfTriangle.Num() * 3) {
    Out.Surface.TriangleUVs.Reset();
  }
  if (Out.Surface.TriangleIndices.Num() < 3) {
    Out.Cards.Reset();
    return false;
  }
  Out.Surface.BuildGrid();
  Out.Surface.BuildUVGrid();
  return true;
}
// 卡片尺度权重的分母下限（cm）。
//
// 权重 = 顶点在卡片轴上的投影 / MaxProjection，后者是「卡片沿自身轴向的跨度」。当一张卡片本身
// 只有 0.6~0.9cm 长（Megascans 的小叶片被裁切成短卡片时很常见），权重斜坡会在相邻顶点之间
// 走出 0.2~0.3 的落差——这是真实的连续梯度，紧贴的碎片之间不会裂开（位置重合顶点的位移差
// 实测 ≤0.0004cm），但整片叶子会在极短距离内被弯折，视觉上是「局部被拧住」。
// 给分母设 2cm 下限后权重梯度被限制在 1/2 每 cm，实测 Desert_Cotton_l9uj50a_07 跨接缝
// 最大位移差 0.52cm -> 0.19cm、超过 0.1 的边 113 -> 0，代价是 30% 的短叶片摆幅降到约 55%
// （这些叶片本身只有厘米级，观感影响小）。调大到 5cm 可进一步压到 0.08cm，但 66% 的卡片都会被影响。
// Limit the axial gradient on very small cards, including short blades inside a grass clump.
constexpr float MinPlantWindWeightSpan = 2.0f;

// 合成 SpeedTree 风：写 branch1（UV1/UV2）与 branch2（UV3）数据。
// Grass and Herb use the supporting blade or leaf axis and the height within the original plant.
// Fern/Bush 权重仍以“原始卡片”为尺度：Masked 网格自身的连通片就是卡片；不透明裁切（_OPAQUE）网格的碎片
//   远小于卡片，必须用 CardReference（未裁切 FBX 推导的卡片参数）映射回卡片再取权重，否则碎片内
//   权重瞬间走完 0..1，整片被拉成条状。没有参考时回退到按自身碎片推导（旧行为）。
//   裁切网格的卡片归属优先用 UV0 反查 CardReference（裁切网格完整继承源 UV0），UV 缺失或未命中
//   时回退 3D 最近三角形；两种路径都会再经下面的“近距一致性”分组统一到同一张卡。
// 近距一致性分组的碎片数上限。
//
// 上限的作用是防止并查集传递把整株并成一个组（Desert_Cotton_05 实测单组吞掉 7120 个碎片，
// 整株绕同一锚点弯曲，视觉上就是「蠕虫」）。但 Fern 的叶片形态使这个数字必须放宽：同一条
// 羽叶在裁切（_OPAQUE）网格里会被切成数百个碎片 —— 实测 Beech_Fern_axz0tqu：_01 297 片、
// _02 231 片、_04 172 片。32 的硬上限必然把一条羽叶拆成十几组，各组投票后落到不同卡片，
// 于是「茎秆与叶片分离」。Fern 放到 512（覆盖一条羽叶的全部碎片，仍比整株量级小一个数量级，
// 蠕虫场景依旧被挡住）；其余预设保持 32，行为不变。
static int32 PlantWindConsistencyGroupCap(EPlantWindFrondMergeMode MergeMode) {
  return MergeMode == EPlantWindFrondMergeMode::ConnectedCluster ? 512 : 32;
}

// UV3 是带 Ripple 的打包数据，必须 32bit UV 精度，因此同时把该 LOD 的 UV 精度设为全精度。
// Atlas and Opaque variants can share an MI. Derive one decoding domain from
// the complete source asset, including variants outside the current export.
struct FPlantBranch2Bounds {
  FVector3f Min{0.f, 0.f, 0.f};
  FVector3f Max{1.f, 16.f, 1.f};

  int32 EncodeDirection(const FVector3f& Direction) const {
    const auto Target = Direction.GetSafeNormal();
    int32 Best = 0;
    float BestDot = -2.f;
    for (int32 Code = 0; Code <= AssetHivePlantWind::UV3CodeMax; ++Code) {
      const float Packed = FMath::Lerp(Min.Y, Max.Y, float(Code) / AssetHivePlantWind::UV3CodeMax);
      const float Dot = FVector3f::DotProduct(AssetHivePlantWind::DecodeDirection(Packed), Target);
      if (Dot > BestDot) { BestDot = Dot; Best = Code; }
    }
    return Best;
  }
};

static FPlantBranch2Bounds GetPlantBranch2Bounds(const FJsonObject& Variants) {
  FBox2f Domain(ForceInit);
  auto ReadVector = [](const FJsonObject& Object, const TCHAR* Field, FVector3f& Out) {
    const TArray<TSharedPtr<FJsonValue>>* Items = nullptr;
    if (!Object.TryGetArrayField(Field, Items) || Items->Num() != 3) return false;
    for (int32 I=0; I<3; ++I) {
      double V;
      if (!(*Items)[I]->TryGetNumber(V) || !FMath::IsFinite(V)) return false;
      Out[I] = float(V);
    }
    return true;
  };
  for (const auto& Pair : Variants.Values) {
    const auto* Variant = Pair.Value->AsObject().Get();
    const TSharedPtr<FJsonObject>* Frame = nullptr;
    const TArray<TSharedPtr<FJsonValue>>* Axes = nullptr;
    FVector3f Size;
    if (!Variant || !Variant->TryGetObjectField(TEXT("frame"), Frame) ||
        !ReadVector(**Frame, TEXT("sizeCm"), Size) ||
        !Variant->TryGetArrayField(TEXT("secondaryAxes"), Axes)) continue;
    for (const auto& Value : *Axes) {
      const auto* Axis = Value->AsObject().Get();
      FVector3f Base, Tip;
      if (!Axis || !ReadVector(*Axis,TEXT("base"),Base) || !ReadVector(*Axis,TEXT("tip"),Tip)) continue;
      // Older contour FBXs can face any of the four quarter turns. Their
      // source bounds rotate too. Keep the same MI valid for each orientation.
      auto P = Base;
      auto D = (Tip-Base)*Size;
      for (int32 Turn=0; Turn<4; ++Turn) {
        Domain += FVector2f(AssetHivePlantWind::PackPosition(P), AssetHivePlantWind::PackDirection(D,true));
        P = FVector3f(1.f-P.Y,P.X,P.Z);
        D = FVector3f(-D.Y,D.X,D.Z);
      }
    }
  }
  FPlantBranch2Bounds Bounds;
  if (Domain.bIsValid) {
    Bounds.Min = FVector3f(Domain.Min.X, Domain.Min.Y, 0.f);
    Bounds.Max = FVector3f(Domain.Max.X, Domain.Max.Y, .64f);
  }
  return Bounds;
}

static TSet<int32> GetSharedOnlyPlantLods(const TSharedPtr<FJsonObject>& Source) {
  TSet<int32> Result;
  const TSharedPtr<FJsonObject>* Lods=nullptr;
  if (!Source || !Source->TryGetObjectField(TEXT("lods"),Lods) || !Lods || !Lods->IsValid()) return Result;
  for (const auto& Pair : (*Lods)->Values) {
    const FString Key(*Pair.Key);
    const int32 Index=FCString::Atoi(*Key);
    const auto Record=Pair.Value->AsObject();
    const TArray<TSharedPtr<FJsonValue>>* Layers=nullptr;
    if (Index>0 && FString::FromInt(Index)==Key && Record &&
        Record->TryGetArrayField(TEXT("layers"),Layers) && Layers->Num()==1 &&
        (*Layers)[0]->AsString()==TEXT("Shared")) Result.Add(Index);
  }
  return Result;
}

static bool ApplySyntheticSpeedTreeWind(UStaticMesh *StaticMesh, EPlantSyntheticWind Style,
                                        const FPlantWindCardReference *CardReference,
                                        FString &OutSummary, const FPlantBranch2Bounds& DecodeBounds = {},
                                        bool bOpaqueCut = false, const TSet<int32>* SharedOnlyLods = nullptr) {
  OutSummary.Reset();
  if (!StaticMesh || StaticMesh->GetNumSourceModels() == 0) {
    return false;
  }

  struct FPlantWindIsland {
    FVector3f BasePosition = FVector3f::ZeroVector;
    // UV1.x（PackedPosition）编码用的位置：SpeedTree 实测为叶片顶部，不是基部。
    FVector3f WindPosition = FVector3f::ZeroVector;
    FVector3f Direction = FVector3f(0.0f, 0.0f, 1.0f);
    float PackedPosition = 0.0f;
    float PackedDirection = 0.0f;
    // UV2.g：SpeedTree 的 ripple 权重（逐风单元/逐叶）。
    float RippleWeight = 0.0f;
    int32 PositionCode = 0;
    int32 DirectionCode = 0;
    float MaxProjection = 1.0f;
    FVector3f SupportBase = FVector3f::ZeroVector;
    FVector3f SupportDirection = FVector3f::UpVector;
    float SupportSpan = 1.f;
  };

  bool bUseCardReference = CardReference && CardReference->IsValid();
  FPlantWindCardReference HerbLodReference;
  if (Style==EPlantSyntheticWind::Herb && !bUseCardReference && StaticMesh->GetNumSourceModels()>1)
    BuildPlantWindCardReference(StaticMesh,EPlantWindFrondMergeMode::None,HerbLodReference,false,true);
  const bool bWriteBranch2 = bUseCardReference && CardReference->bAssetUsesBranch2.IsSet()
      ? CardReference->bAssetUsesBranch2.GetValue()
      : HasSyntheticBranch2(Style) || (bUseCardReference && !CardReference->LayerBindings.IsEmpty());
  const EPlantWindFrondMergeMode MergeMode = PlantWindMergeMode(Style);
  FVector3f ReferenceMin = FVector3f::ZeroVector;
  FVector3f ReferenceMax = FVector3f::ZeroVector;
  const int32 RequiredChannels = bWriteBranch2 ? 4 : 3;
  int32 ProcessedLods = 0;
  int32 TotalIslands = 0;
  int32 TotalIslandsBeforeWeld = 0;
  int32 TotalWeldMergedVertices = 0;
  int32 TotalVertices = 0;
  int32 TotalContactBlendedVertices = 0;
  int32 TotalCardMappedVertices = 0;
  int32 TotalCardFallbackVertices = 0;
  int32 TotalCardMappedIslands = 0;
  int32 TotalCardFallbackIslands = 0;
  int32 RawCardHitVertices = 0;
  int32 TotalUVMigratedVertices = 0;
  int32 ProjectedCutCorners = 0, FallbackCutCorners = 0;
  float MaxCardMatchDistance = 0.0f;
  TSet<int32> UsedCards;
  int32 TotalConsistencyGroups = 0;
  int32 TotalConsistencyMergedIslands = 0;
  int32 TotalConsistencyMaxGroupIslands = 0;
  // 因组规模上限被放弃的合并次数（日志用）。
  int32 TotalConsistencyCappedUnions = 0;
  float TotalNearCardDistance = 0.0f;
  int32 TotalConsolidatedFronds = 0;
  int32 TotalFrondMergedIslands = 0;
  float TotalJoinDistanceMax = 0.0f;
  // Fern（F1–F6）统计：簇数 / rachis / 结构边 / 回退 LOD / 接缝焊接顶点。
  int32 TotalFernClusters = 0;
  int32 TotalFernRachis = 0;
  int32 TotalFernCandidatePairs = 0;
  int32 TotalFernMergedPairs = 0;
  int32 TotalFernRejectedSpan = 0;
  int32 TotalFernRejectedRachis = 0;
  int32 TotalFernFallbackLods = 0;
  int32 TotalFernStructuralSeams = 0;
  int32 TotalSeamWeldedVertices = 0;

  for (int32 LodIndex = 0; LodIndex < StaticMesh->GetNumSourceModels(); ++LodIndex) {
    if (LodIndex>0 && HerbLodReference.IsValid()) { CardReference=&HerbLodReference; bUseCardReference=true; }
    FMeshDescription *Mesh = StaticMesh->GetMeshDescription(LodIndex);
    if (!Mesh || Mesh->Triangles().Num() == 0) {
      continue;
    }
    FStaticMeshAttributes Attributes(*Mesh);
    Attributes.Register(true);
    TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
    TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
    const int32 VertexCount = Mesh->Vertices().Num();
    if (VertexCount == 0) {
      continue;
    }
    if (SharedOnlyLods && SharedOnlyLods->Contains(LodIndex)) {
      if (UVs.GetNumChannels()<RequiredChannels) UVs.SetNumChannels(RequiredChannels);
      for (const auto VI : Mesh->VertexInstances().GetElementIDs()) {
        UVs.Set(VI,1,FVector2f::ZeroVector);
        UVs.Set(VI,2,FVector2f::ZeroVector);
        if (bWriteBranch2) UVs.Set(VI,3,AssetHivePlantWind::EncodeUV3(0,0,0,0.f));
      }
      StaticMesh->GetSourceModel(LodIndex).BuildSettings.bUseFullPrecisionUVs=true;
      StaticMesh->CommitMeshDescription(LodIndex);
      ++ProcessedLods; TotalVertices+=VertexCount;
      UE_LOG(LogTemp,Display,TEXT("AssetHive wind %s LOD%d: Billboard uses Shared only; Branch1, Branch2 and Ripple weights are zero"),
             *StaticMesh->GetName(),LodIndex);
      continue;
    }
    FPlantWindIslandParameters IslandParameters;
    const bool bOriginalLayerMesh = bUseCardReference && CardReference->bFromLayerFile && CardReference->OriginalDescription==Mesh;
    if (!ComputePlantWindIslands(*Mesh, IslandParameters, bOriginalLayerMesh,
        bOriginalLayerMesh ? CardReference->LayerPrecisionWeldEpsilon : 0.f)) {
      continue;
    }
    // Grass / Fern 按 SpeedTree frond 规则共享风单元；Bush（branch2->UV3）保留逐片记录。
    FPlantWindFrondParameters FrondParameters;
    // F1–F6 结构（Fern 专用）：簇参数 + 结构接缝集合，供下面的 F5 接缝焊接使用。
    FPlantWindFernStructure FernStructure;
    const bool bUseFronds =
        MergeMode != EPlantWindFrondMergeMode::None &&
        ComputePlantWindFronds(*Mesh, IslandParameters, MergeMode, FrondParameters,
                               &FernStructure) &&
        FrondParameters.Num() > 0;

    if (ProcessedLods == 0) {
      ReferenceMin = bUseCardReference ? CardReference->MeshMin : IslandParameters.MeshMin;
      ReferenceMax = bUseCardReference ? CardReference->MeshMax : IslandParameters.MeshMax;
    }
    // Grass 高度归一化（SpeedTree 原生口径）：裁切网格继承源卡片空间坐标，但自身只保留
    // 上部叶片，直接用自身 bbox 会把整片压到接近 1（僵硬）；有来源参考时优先用来源包围盒。
    const FVector3f WindBoundsMin = ReferenceMin;
    const FVector3f WindBoundsMax = ReferenceMax;
    const FVector3f MeshSize = WindBoundsMax - WindBoundsMin;
    const float WindBoundsHeight =
        FMath::Max(WindBoundsMax.Z - WindBoundsMin.Z, KINDA_SMALL_NUMBER);
    const FVector3f SafeMeshSize(FMath::Max(MeshSize.X, KINDA_SMALL_NUMBER),
                                 FMath::Max(MeshSize.Y, KINDA_SMALL_NUMBER),
                                 FMath::Max(MeshSize.Z, KINDA_SMALL_NUMBER));
    // UV2.g carries ripple independently of the optional Branch2 channel.
    const FVector3f CrownCenter = 0.5f * (WindBoundsMin + WindBoundsMax);
    // Nearly planar mats have no usable ground-to-canopy height gradient.
    const float CoverHeightBlend = FMath::Clamp(MeshSize.Z / FMath::Max(0.1f * MeshSize.Size2D(), KINDA_SMALL_NUMBER), 0.f, 1.f);
    const auto PackAt = [&](const FVector3f &P) {
      return AssetHivePlantWind::PackPosition((P - WindBoundsMin) / SafeMeshSize);
    };
    auto PackWindSource = [&](FPlantWindIsland &Source, const FVector3f &BasePosition,
                              const FVector3f &WindPosition, const FVector3f &Direction,
                              const FVector3f &PhaseAnchor, float MaxProjection) {
      Source.BasePosition = BasePosition;
      Source.WindPosition = WindPosition;
      Source.Direction = Direction;
      Source.MaxProjection = MaxProjection;
      // On a drooping palm frond the lowest end can be its free tip.
      const FVector3f End = BasePosition + Direction * MaxProjection;
      if (Style == EPlantSyntheticWind::Palm &&
          (End - CrownCenter).SizeSquared2D() < (BasePosition - CrownCenter).SizeSquared2D()) {
        Source.BasePosition = End;
        Source.WindPosition = BasePosition;
        Source.Direction = -Direction;
      }
      Source.PackedPosition = PackAt(Source.WindPosition);
      if (bWriteBranch2) {
        // Save the child's attachment and local axis before packing its support into UV1.
        Source.PositionCode = AssetHivePlantWind::ToUV3Code(PackAt(Source.BasePosition),
            AssetHivePlantWind::PositionMin, AssetHivePlantWind::PositionRange, AssetHivePlantWind::UV3CodeMax);
        Source.DirectionCode = AssetHivePlantWind::ToUV3Code(
            AssetHivePlantWind::PackDirection(Source.Direction, true), AssetHivePlantWind::DirectionMin,
            AssetHivePlantWind::DirectionRange, AssetHivePlantWind::UV3CodeMax);
      } else {
        Source.PackedDirection = AssetHivePlantWind::PackDirection(
            AssetHivePlantWind::JitterGrassWindDirection(PhaseAnchor, Source.Direction), false);
      }
      Source.RippleWeight = AssetHivePlantWind::PackGrassRippleWeight(PhaseAnchor);
    };
    FPlantWindFrondParameters Supports;
    if (bWriteBranch2 && Style!=EPlantSyntheticWind::Herb && !bUseCardReference) {
      ComputePlantWindFronds(*Mesh, IslandParameters, EPlantWindFrondMergeMode::ConnectedCluster, Supports);
    }
    const auto PackSupport = [&](FPlantWindIsland &Source, const FVector3f &Base, const FVector3f &Axis, float Span) {
      if (Style == EPlantSyntheticWind::Palm) {
        // A Games frond carries the leaflet through Branch1; Branch2 rotates the
        // leaflet about its own attachment. Orient a drooping rachis out of the crown.
        const FVector3f Tip = Base + Axis * Span;
        const bool bReverse = (Tip - CrownCenter).SizeSquared2D() < (Base - CrownCenter).SizeSquared2D();
        Source.SupportBase = bReverse ? Tip : Base;
        Source.SupportDirection = bReverse ? -Axis : Axis;
        Source.SupportSpan = FMath::Max(Span, MinPlantWindWeightSpan);
        Source.PackedPosition = PackAt(Source.SupportBase);
        Source.PackedDirection = AssetHivePlantWind::PackDirection(Source.SupportDirection, false);
        return;
      }
      // Tilt the supporting limb toward its attachment. The upward component also gives
      // isolated leaf cards a stable coarse direction when no adjoining stem was scanned.
      const FVector3f StemBase(CrownCenter.X, CrownCenter.Y, WindBoundsMin.Z);
      const FVector3f Limb = (Base - StemBase).GetSafeNormal() + FVector3f::UpVector + Axis * 0.5f;
      Source.PackedPosition = PackAt(FMath::Lerp(StemBase, Base, 0.65f));
      Source.PackedDirection = AssetHivePlantWind::PackDirection(
          AssetHivePlantWind::JitterGrassWindDirection(Base, Limb.GetSafeNormal()), false);
    };

    TArray<FPlantWindIsland> Islands;
    Islands.SetNum(IslandParameters.Num());
    for (int32 IslandIndex = 0; !bOriginalLayerMesh && IslandIndex < IslandParameters.Num(); ++IslandIndex) {
      const int32 FrondIndex =
          bUseFronds && FrondParameters.FrondOfIsland.IsValidIndex(IslandIndex)
              ? FrondParameters.FrondOfIsland[IslandIndex]
              : INDEX_NONE;
      // A confirmed supporting axis owns one phase in both the source mesh and its cut-card reference.
      const FVector3f PhaseAnchor =
          IslandParameters.BasePosition.IsValidIndex(IslandIndex)
              ? IslandParameters.BasePosition[IslandIndex]
              : Islands[IslandIndex].BasePosition;
      if (FrondParameters.BasePosition.IsValidIndex(FrondIndex)) {
        PackWindSource(
            Islands[IslandIndex], FrondParameters.BasePosition[FrondIndex],
            FrondParameters.TipPosition.IsValidIndex(FrondIndex)
                ? FrondParameters.TipPosition[FrondIndex]
                : FrondParameters.BasePosition[FrondIndex],
            FrondParameters.Direction[FrondIndex],
            FrondParameters.BasePosition[FrondIndex],
            FrondParameters.MaxProjection[FrondIndex]);
      } else {
        PackWindSource(
            Islands[IslandIndex], IslandParameters.BasePosition[IslandIndex],
            IslandParameters.TipPosition.IsValidIndex(IslandIndex)
                ? IslandParameters.TipPosition[IslandIndex]
                : IslandParameters.BasePosition[IslandIndex],
            IslandParameters.Direction[IslandIndex], PhaseAnchor,
            IslandParameters.MaxProjection[IslandIndex]);
      }
      if (bWriteBranch2) {
        const int32 Support = Supports.FrondOfIsland.IsValidIndex(IslandIndex) ? Supports.FrondOfIsland[IslandIndex] : INDEX_NONE;
        FPlantWindIsland &Source = Islands[IslandIndex];
        PackSupport(Source, Supports.BasePosition.IsValidIndex(Support) ? Supports.BasePosition[Support] : Source.BasePosition,
                    Supports.Direction.IsValidIndex(Support) ? Supports.Direction[Support] : Source.Direction,
                    Supports.MaxProjection.IsValidIndex(Support) ? Supports.MaxProjection[Support] : Source.MaxProjection);
      }
    }

    // 裁切网格：把顶点映射回原始卡片（最近三角形，距离≈0），权重改用卡片尺度。
    // 连通片表决：同一片（裁切碎片）内所有顶点统一使用同一个卡片。逐顶点写数据时个别顶点
    // 未命中会回退碎片级参数，同一片内出现两套锚点/方向/权重 -> WPO 顶点撕裂。
    TArray<int32> CardIndexByVertex;
    TArray<float> CardDistanceByVertex;
    TArray<int32> IslandCardIndex;
    TArray<int32> IslandResolvedCardIndex;
    TArray<FPlantWindIsland> PackedCards;
    // 本网格卡片映射回退的碎片数（卡片模式刚性判定用；0 = 全部碎片命中卡片）。
    int32 MeshCardFallbackIslands = 0;
    if (bOriginalLayerMesh) {
      // The source description already has the exact verified island indices.
      // Projecting each original vertex back to its own atlas can be quadratic.
      IslandResolvedCardIndex.SetNumUninitialized(IslandParameters.Num());
      for (int32 I=0; I<IslandResolvedCardIndex.Num(); ++I) {
        IslandResolvedCardIndex[I]=I;
        UsedCards.Add(I);
      }
      TotalCardMappedVertices+=VertexCount;
      RawCardHitVertices+=VertexCount;
      TotalCardMappedIslands+=IslandParameters.Num();
    } else if (bUseCardReference) {
      PackedCards.SetNum(CardReference->Cards.Num());
      for (int32 CardIndex = 0; CardIndex < CardReference->Cards.Num(); ++CardIndex) {
        const AssetHivePlantWind::FPlantWindCard &Card =
            CardReference->Cards[CardIndex];
        PackWindSource(PackedCards[CardIndex], Card.BasePosition, Card.WindPosition,
                       Card.Direction, Card.BasePosition, Card.MaxProjection);
        if (bWriteBranch2) PackSupport(PackedCards[CardIndex], Card.SupportBase, Card.SupportDirection, Card.SupportSpan);
      }
      CardIndexByVertex.SetNumUninitialized(VertexCount);
      CardDistanceByVertex.SetNumUninitialized(VertexCount);
      // UV0 迁移（opaque 分组策略，2026-10-07）：裁切网格由源卡片裁出，UV0 与源网格一致
      // （实测命中 100%）。先用 UV0 反查卡片、在候选内用 3D 位置消歧，贴合双层卡片不会串层；
      // UV 缺失或未命中再回退 3D 最近三角形。两者随后统一走下面的一致性分组。
      const bool bHasCutUV0 = UVs.GetNumChannels() > 0;
      TArray<FVector2f> UV0ByVertex;
      TArray<bool> HasUV0ByVertex;
      if (bHasCutUV0) {
        UV0ByVertex.Init(FVector2f::ZeroVector, VertexCount);
        HasUV0ByVertex.Init(false, VertexCount);
        for (const FVertexInstanceID VertexInstanceID :
             Mesh->VertexInstances().GetElementIDs()) {
          const int32 InstanceVertexIndex =
              Mesh->GetVertexInstanceVertex(VertexInstanceID).GetValue();
          if (InstanceVertexIndex < 0 || InstanceVertexIndex >= VertexCount ||
              HasUV0ByVertex[InstanceVertexIndex]) {
            continue;
          }
          UV0ByVertex[InstanceVertexIndex] = UVs.Get(VertexInstanceID, 0);
          HasUV0ByVertex[InstanceVertexIndex] = true;
        }
      }
      for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
        const FVertexID VertexID(VertexIndex);
        float Distance = 0.0f;
        int32 CardIndex = INDEX_NONE;
        if (bHasCutUV0 && HasUV0ByVertex[VertexIndex]) {
          CardIndex = CardReference->Surface.FindCardByUV(
              UV0ByVertex[VertexIndex], Positions[VertexID], Distance);
          if (CardIndex != INDEX_NONE) {
            TotalUVMigratedVertices += 1;
          }
        }
        if (CardIndex == INDEX_NONE) {
          const int32 Triangle =
              CardReference->Surface.FindNearestTriangle(Positions[VertexID],
                                                         Distance);
          if (Triangle != INDEX_NONE) {
            CardIndex = CardReference->Surface.CardOfTriangle[Triangle];
          }
        }
        CardIndexByVertex[VertexIndex] =
            PackedCards.IsValidIndex(CardIndex) ? CardIndex : INDEX_NONE;
        CardDistanceByVertex[VertexIndex] = Distance;
        if (CardIndexByVertex[VertexIndex] != INDEX_NONE) {
          RawCardHitVertices += 1;
          MaxCardMatchDistance = FMath::Max(MaxCardMatchDistance, Distance);
        }
      }

      struct FPlantWindCardVote {
        int32 Count = 0;
        double DistanceSum = 0.0;
      };
      auto ChooseBestCard = [](const TMap<int32, FPlantWindCardVote> &InVotes) {
        int32 BestCard = INDEX_NONE;
        int32 BestCount = 0;
        double BestDistanceSum = TNumericLimits<double>::Max();
        for (const TPair<int32, FPlantWindCardVote> &Vote : InVotes) {
          if (BestCard == INDEX_NONE || Vote.Value.Count > BestCount ||
              (Vote.Value.Count == BestCount &&
               (Vote.Value.DistanceSum < BestDistanceSum ||
                (Vote.Value.DistanceSum == BestDistanceSum &&
                 Vote.Key < BestCard)))) {
            BestCard = Vote.Key;
            BestCount = Vote.Value.Count;
            BestDistanceSum = Vote.Value.DistanceSum;
          }
        }
        return BestCard;
      };
      // 兜底：碎片级「最近卡片」多数表决（顶点级计票，保留原有行为）。
      TArray<TMap<int32, FPlantWindCardVote>> IslandVotes;
      IslandVotes.SetNum(Islands.Num());
      for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
        const int32 CardIndex = CardIndexByVertex[VertexIndex];
        if (CardIndex == INDEX_NONE) {
          continue;
        }
        const int32 IslandIndex = IslandParameters.IslandOfVertex[VertexIndex];
        FPlantWindCardVote &Vote = IslandVotes[IslandIndex].FindOrAdd(CardIndex);
        Vote.Count += 1;
        Vote.DistanceSum += CardDistanceByVertex[VertexIndex];
      }
      IslandCardIndex.Init(INDEX_NONE, Islands.Num());
      for (int32 IslandIndex = 0; IslandIndex < Islands.Num(); ++IslandIndex) {
        IslandCardIndex[IslandIndex] = ChooseBestCard(IslandVotes[IslandIndex]);
      }

      // 近距卡片集合：裁切顶点理论上落在原始卡片表面（距离≈0）。贴合/叠放的多张卡片会同时
      // 进入同一顶点的近距集合——这是“同一表面被不同卡片切开”撕裂（相邻顶点两套参数）的判别依据。
      const float NearCardDistance =
          FMath::Clamp(CardReference->Surface.GetDiagonal() * 0.0025f, 0.1f, 0.5f);
      TotalNearCardDistance = FMath::Max(TotalNearCardDistance, NearCardDistance);
      TArray<int32> NearCardFlat;
      TArray<float> NearCardDistanceFlat;
      TArray<int32> NearCardOffset;
      NearCardOffset.SetNumUninitialized(VertexCount + 1);
      NearCardFlat.Reserve(VertexCount * 2);
      NearCardDistanceFlat.Reserve(VertexCount * 2);
      {
        TMap<int32, float> NearScratch;
        for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
          NearCardOffset[VertexIndex] = NearCardFlat.Num();
          CardReference->Surface.CollectNearCards(
              Positions[FVertexID(VertexIndex)], NearCardDistance, NearScratch);
          int32 Added = 0;
          for (const TPair<int32, float> &Pair : NearScratch) {
            if (!PackedCards.IsValidIndex(Pair.Key)) {
              continue;
            }
            NearCardFlat.Add(Pair.Key);
            NearCardDistanceFlat.Add(FMath::Sqrt(Pair.Value));
            Added += 1;
          }
          if (Added == 0 && CardIndexByVertex[VertexIndex] != INDEX_NONE) {
            NearCardFlat.Add(CardIndexByVertex[VertexIndex]);
            NearCardDistanceFlat.Add(CardDistanceByVertex[VertexIndex]);
          }
        }
        NearCardOffset[VertexCount] = NearCardFlat.Num();
      }

      // 碎片候选卡片：≥90% 顶点近距的卡片（放松到 50%），仍为空时退回最近卡片表决结果。
      TArray<int32> IslandVertexCounts;
      IslandVertexCounts.Init(0, Islands.Num());
      for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
        IslandVertexCounts[IslandParameters.IslandOfVertex[VertexIndex]] += 1;
      }
      TArray<TSet<int32>> IslandCandidateCards;
      IslandCandidateCards.SetNum(Islands.Num());
      {
        TMap<uint64, int32> NearCountByIslandCard;
        NearCountByIslandCard.Reserve(NearCardFlat.Num());
        for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
          const int32 IslandIndex = IslandParameters.IslandOfVertex[VertexIndex];
          for (int32 NearIndex = NearCardOffset[VertexIndex];
               NearIndex < NearCardOffset[VertexIndex + 1]; ++NearIndex) {
            const uint64 Key =
                (static_cast<uint64>(static_cast<uint32>(IslandIndex)) << 32) |
                static_cast<uint32>(NearCardFlat[NearIndex]);
            NearCountByIslandCard.FindOrAdd(Key) += 1;
          }
        }
        for (const TPair<uint64, int32> &Pair : NearCountByIslandCard) {
          const int32 IslandIndex = static_cast<int32>(Pair.Key >> 32);
          const int32 CardIndex = static_cast<int32>(Pair.Key & 0xFFFFFFFFull);
          if (!IslandCandidateCards.IsValidIndex(IslandIndex) ||
              !PackedCards.IsValidIndex(CardIndex) ||
              IslandVertexCounts[IslandIndex] <= 0) {
            continue;
          }
          if (Pair.Value * 10 >= IslandVertexCounts[IslandIndex] * 9) {
            IslandCandidateCards[IslandIndex].Add(CardIndex);
          }
        }
        for (const TPair<uint64, int32> &Pair : NearCountByIslandCard) {
          const int32 IslandIndex = static_cast<int32>(Pair.Key >> 32);
          const int32 CardIndex = static_cast<int32>(Pair.Key & 0xFFFFFFFFull);
          if (!IslandCandidateCards.IsValidIndex(IslandIndex) ||
              IslandCandidateCards[IslandIndex].Num() > 0 ||
              !PackedCards.IsValidIndex(CardIndex) ||
              IslandVertexCounts[IslandIndex] <= 0) {
            continue;
          }
          if (Pair.Value * 2 >= IslandVertexCounts[IslandIndex]) {
            IslandCandidateCards[IslandIndex].Add(CardIndex);
          }
        }
        for (int32 IslandIndex = 0; IslandIndex < Islands.Num(); ++IslandIndex) {
          if (IslandCandidateCards[IslandIndex].Num() == 0 &&
              IslandCardIndex.IsValidIndex(IslandIndex) &&
              PackedCards.IsValidIndex(IslandCardIndex[IslandIndex])) {
            IslandCandidateCards[IslandIndex].Add(IslandCardIndex[IslandIndex]);
          }
        }
      }

      // 邻接统一：空间相接（顶点距离 < NeighborDistance）且共享候选卡片的碎片并入同一组。
      // 贴合的双层叶片/相邻碎片被统一到同一张卡，消除相邻顶点两套锚点/方向/权重造成的撕裂。
      // 组规模上限（2026-10-09 二轮修正）：邻接统一是为了把「同一张叶片被切成多片」的局部碎片
      // 归到同一张卡；但并查集是传递的，密集裁切网格里几十个碎片连环相接后会把整株并成一个组，
      // 组内投票又让整组落到同一张卡——Desert_Cotton_05 实测一个组吃到 7120 个碎片（占全网格约 70%），
      // 整株绕同一锚点弯曲，视觉上就是「蠕虫」。这里对组规模设上限：超过上限的合并直接放弃，
      // 统一只保留局部（同叶片尺度）范围。
      // 2026-10-15 三轮修正：上限按预设取值（Fern 的羽叶碎片数远大于 32，见
      // PlantWindConsistencyGroupCap 的说明）。
      const int32 MaxConsistencyGroupIslands =
          PlantWindConsistencyGroupCap(MergeMode);
      TArray<int32> GroupParents;
      GroupParents.SetNumUninitialized(Islands.Num());
      for (int32 IslandIndex = 0; IslandIndex < GroupParents.Num(); ++IslandIndex) {
        GroupParents[IslandIndex] = IslandIndex;
      }
      TArray<int32> GroupMemberCounts;
      GroupMemberCounts.Init(1, Islands.Num());
      auto FindGroupRoot = [&GroupParents](int32 Index) {
        while (GroupParents[Index] != Index) {
          GroupParents[Index] = GroupParents[GroupParents[Index]];
          Index = GroupParents[Index];
        }
        return Index;
      };
      const float NeighborDistance = FMath::Clamp(NearCardDistance * 2.7f, 0.3f, 0.6f);
      // Fern（ConnectedCluster）的邻接统一放宽（2026-10-15 三轮修正）：不再要求两片
      // **共享候选卡片**，只按几何贴合并组，并用"合并后组跨度"挡住整株并成一组。
      //
      // 为什么必须放宽：裁切网格的碎片在 UV0 上可能落到不同源卡片（实测
      // Beech_Fern_axz0tqu_04 有 3 片与主组不共享候选卡），旧前提让它们**永远**并不到
      // 一起 —— 同一条羽叶落在 2 张卡上，叶片与茎秆各持一条梯度，表现就是"叶片和茎秆分离"。
      // 跨度上限 30cm：覆盖一条羽叶（实测羽叶对角线约 20cm），远小于整株尺度，传递式
      // 合并还没走到整株就会被挡住（对照 Desert_Cotton_05 的"蠕虫"案例）。
      // Grass / Bush 保持原行为：仍要求共享候选卡片，跨度不参与判定。
      const bool bFernGrouping = (MergeMode == EPlantWindFrondMergeMode::ConnectedCluster);
      constexpr float FernGroupSpanLimit = 30.0f;
      // 组包围盒：初值取各碎片自身的包围盒，并组时做并集，用于上面的跨度判据。
      TArray<FVector3f> GroupBoundsMin;
      TArray<FVector3f> GroupBoundsMax;
      GroupBoundsMin.SetNum(Islands.Num());
      GroupBoundsMax.SetNum(Islands.Num());
      for (int32 IslandIndex = 0; IslandIndex < Islands.Num(); ++IslandIndex) {
        GroupBoundsMin[IslandIndex] = FVector3f(MAX_flt, MAX_flt, MAX_flt);
        GroupBoundsMax[IslandIndex] = FVector3f(-MAX_flt, -MAX_flt, -MAX_flt);
      }
      for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
        const int32 IslandIndex = IslandParameters.IslandOfVertex[VertexIndex];
        if (!GroupBoundsMin.IsValidIndex(IslandIndex)) {
          continue;
        }
        const FVector3f P = Positions[FVertexID(VertexIndex)];
        FVector3f &BoundsMin = GroupBoundsMin[IslandIndex];
        FVector3f &BoundsMax = GroupBoundsMax[IslandIndex];
        BoundsMin = FVector3f(FMath::Min(BoundsMin.X, P.X), FMath::Min(BoundsMin.Y, P.Y),
                              FMath::Min(BoundsMin.Z, P.Z));
        BoundsMax = FVector3f(FMath::Max(BoundsMax.X, P.X), FMath::Max(BoundsMax.Y, P.Y),
                              FMath::Max(BoundsMax.Z, P.Z));
      }
      {
        TMap<FIntVector, TArray<int32>> VertexGrid;
        VertexGrid.Reserve(VertexCount);
        const float GridCell = FMath::Max(NeighborDistance, 1e-3f);
        const float NeighborDistanceSquared = NeighborDistance * NeighborDistance;
        for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
          const FVector3f Position = Positions[FVertexID(VertexIndex)];
          const FIntVector Key(
              FMath::FloorToInt(Position.X / GridCell),
              FMath::FloorToInt(Position.Y / GridCell),
              FMath::FloorToInt(Position.Z / GridCell));
          const int32 IslandIndex = IslandParameters.IslandOfVertex[VertexIndex];
          const TSet<int32> &CandidateCards = IslandCandidateCards[IslandIndex];
          for (int32 OffsetX = -1; OffsetX <= 1; ++OffsetX) {
            for (int32 OffsetY = -1; OffsetY <= 1; ++OffsetY) {
              for (int32 OffsetZ = -1; OffsetZ <= 1; ++OffsetZ) {
                const TArray<int32> *OtherVertices =
                    VertexGrid.Find(Key + FIntVector(OffsetX, OffsetY, OffsetZ));
                if (!OtherVertices) {
                  continue;
                }
                for (const int32 OtherVertex : *OtherVertices) {
                  const int32 OtherIsland =
                      IslandParameters.IslandOfVertex[OtherVertex];
                  if (OtherIsland == IslandIndex) {
                    continue;
                  }
                  if (FVector3f::DistSquared(
                          Position, Positions[FVertexID(OtherVertex)]) >
                      NeighborDistanceSquared) {
                    continue;
                  }
                  const TSet<int32> &OtherCandidateCards =
                      IslandCandidateCards[OtherIsland];
                  const bool bCandidateCardsOrdered =
                      CandidateCards.Num() <= OtherCandidateCards.Num();
                  const TSet<int32> &SmallSet =
                      bCandidateCardsOrdered ? CandidateCards : OtherCandidateCards;
                  const TSet<int32> &LargeSet =
                      bCandidateCardsOrdered ? OtherCandidateCards : CandidateCards;
                  bool bSharedCard = false;
                  for (const int32 CardIndex : SmallSet) {
                    if (LargeSet.Contains(CardIndex)) {
                      bSharedCard = true;
                      break;
                    }
                  }
                  if (bSharedCard || bFernGrouping) {
                    const int32 RootA = FindGroupRoot(IslandIndex);
                    const int32 RootB = FindGroupRoot(OtherIsland);
                    if (RootA != RootB) {
                      const int32 MergedSize =
                          GroupMemberCounts[RootA] + GroupMemberCounts[RootB];
                      const FVector3f MergedMin(
                          FMath::Min(GroupBoundsMin[RootA].X, GroupBoundsMin[RootB].X),
                          FMath::Min(GroupBoundsMin[RootA].Y, GroupBoundsMin[RootB].Y),
                          FMath::Min(GroupBoundsMin[RootA].Z, GroupBoundsMin[RootB].Z));
                      const FVector3f MergedMax(
                          FMath::Max(GroupBoundsMax[RootA].X, GroupBoundsMax[RootB].X),
                          FMath::Max(GroupBoundsMax[RootA].Y, GroupBoundsMax[RootB].Y),
                          FMath::Max(GroupBoundsMax[RootA].Z, GroupBoundsMax[RootB].Z));
                      // Fern 额外的尺度闸门：组跨度超过 FernGroupSpanLimit 就放弃合并，
                      // 避免传递式合并把整株串成一个组（整株绕同一锚点弯曲）。
                      const bool bSpanOk = !bFernGrouping ||
                          (MergedMax - MergedMin).Size() <= FernGroupSpanLimit;
                      if (MergedSize <= MaxConsistencyGroupIslands && bSpanOk) {
                        GroupParents[RootB] = RootA;
                        GroupMemberCounts[RootA] = MergedSize;
                        GroupBoundsMin[RootA] = MergedMin;
                        GroupBoundsMax[RootA] = MergedMax;
                      } else {
                        TotalConsistencyCappedUnions += 1;
                      }
                    }
                  }
                }
              }
            }
          }
          VertexGrid.FindOrAdd(Key).Add(VertexIndex);
        }
      }

      // 组内统一卡片：组内顶点对近距卡片计票（越贴合票数越高），平票取距离和最小者。
      IslandResolvedCardIndex = IslandCardIndex;
      {
        TMap<int32, TMap<int32, FPlantWindCardVote>> GroupVotes;
        for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
          const int32 IslandIndex = IslandParameters.IslandOfVertex[VertexIndex];
          TMap<int32, FPlantWindCardVote> &Votes =
              GroupVotes.FindOrAdd(FindGroupRoot(IslandIndex));
          for (int32 NearIndex = NearCardOffset[VertexIndex];
               NearIndex < NearCardOffset[VertexIndex + 1]; ++NearIndex) {
            FPlantWindCardVote &Vote = Votes.FindOrAdd(NearCardFlat[NearIndex]);
            Vote.Count += 1;
            Vote.DistanceSum += NearCardDistanceFlat[NearIndex];
          }
        }
        for (int32 IslandIndex = 0; IslandIndex < Islands.Num(); ++IslandIndex) {
          const TMap<int32, FPlantWindCardVote> *Votes =
              GroupVotes.Find(FindGroupRoot(IslandIndex));
          if (!Votes) {
            continue;
          }
          const int32 BestCard = ChooseBestCard(*Votes);
          if (PackedCards.IsValidIndex(BestCard)) {
            IslandResolvedCardIndex[IslandIndex] = BestCard;
          }
        }
      }
      // 一致性统计（日志）：合并组数、被统一到邻片卡片的碎片数。
      {
        TSet<int32> Roots;
        Roots.Reserve(Islands.Num());
        TMap<int32, int32> GroupSizes;
        for (int32 IslandIndex = 0; IslandIndex < Islands.Num(); ++IslandIndex) {
          const int32 Root = FindGroupRoot(IslandIndex);
          Roots.Add(Root);
          GroupSizes.FindOrAdd(Root) += 1;
          if (IslandResolvedCardIndex[IslandIndex] != IslandCardIndex[IslandIndex]) {
            TotalConsistencyMergedIslands += 1;
          }
        }
        TotalConsistencyGroups += Roots.Num();
        for (const TPair<int32, int32> &Pair : GroupSizes) {
          TotalConsistencyMaxGroupIslands =
              FMath::Max(TotalConsistencyMaxGroupIslands, Pair.Value);
        }
      }
      // Do not let proximity-based unions transfer a cut leaf onto a different labelled twig.
      if (!CardReference->LayerBindings.IsEmpty()) {
        IslandResolvedCardIndex=IslandCardIndex;
        if (CardReference->OriginalDescription==Mesh)
          for (int32 I=0; I<IslandResolvedCardIndex.Num(); ++I) IslandResolvedCardIndex[I]=I;
      }
      for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
        const int32 IslandIndex = IslandParameters.IslandOfVertex[VertexIndex];
        if (IslandResolvedCardIndex.IsValidIndex(IslandIndex) &&
            IslandResolvedCardIndex[IslandIndex] != INDEX_NONE) {
          TotalCardMappedVertices += 1;
        } else {
          TotalCardFallbackVertices += 1;
        }
      }
      for (int32 IslandIndex = 0; IslandIndex < Islands.Num(); ++IslandIndex) {
        if (IslandResolvedCardIndex.IsValidIndex(IslandIndex) &&
            IslandResolvedCardIndex[IslandIndex] != INDEX_NONE) {
          TotalCardMappedIslands += 1;
          UsedCards.Add(IslandResolvedCardIndex[IslandIndex]);
        } else {
          TotalCardFallbackIslands += 1;
          MeshCardFallbackIslands += 1;
        }
      }
    }
    // ---- F5 结构接缝焊接（仅 Fern 预设）----
    // 裁切碎片、双层面片、叶片-茎秆等「空间贴合但未焊接」的位置，两侧风属性必须一致，否则
    // WPO 位移在接缝处跳变 -> 顶点撕裂。F5 口径（与离线原型 fern-rule5.cjs 的 weldSeams 一致）：
    //   1) 两遍扫描 + 就地更新：跨风单元、贴合半径内的顶点做加权平均；普通接触仅在两侧原始权重
    //      都 <= 0.7 时参与（叶尖保护），结构接缝不受该门控。
    //   2) 结构顶点对（合并边 / 被容量判据拒绝的边 / attach / axial）在低权重区（<= 0.6）直接对插。
    //   3) UV1.x 顶端位置仍按贴合半径平滑（保持既有行为），避免位置编码在接缝处跳变。
    // 仅对 Fern（ConnectedCluster）启用；Grass（FrondLike）保持逐片相位原行为不变。
    // F5 需要 F1–F6 结构（簇 + 结构接缝集合）；不透明确切（_OPAQUE）等超大网格在
    // ComputePlantWindFronds 里被刻意跳过（>2048 连通片），此时回退到旧版贴合带平均，
    // 保证裁切网格的接缝平滑不退化。
    const bool bFernSeamBlend =
        MergeMode == EPlantWindFrondMergeMode::ConnectedCluster &&
        FernStructure.ContactDistance > 0.0f;
    const bool bLegacyContactBlend =
        MergeMode == EPlantWindFrondMergeMode::ConnectedCluster && !bFernSeamBlend;
    const bool bContactBlendEnabled = bFernSeamBlend || bLegacyContactBlend;
    const float ContactBlendRadius =
        bContactBlendEnabled
            ? FMath::Clamp(
                  (bUseCardReference ? CardReference->Surface.GetDiagonal()
                                     : FVector3f::Distance(IslandParameters.MeshMin,
                                                           IslandParameters.MeshMax)) *
                      0.003f,
                  0.05f, 0.5f)
            : 0.0f;
    // 卡片参考模式下的「刚性卡片场」判定（2026-10-09）：
    //   卡片映射（UV0 反查 + 一致性分组）已把每个碎片固定到唯一卡片的锚点/方向/沿轴权重场，
    //   同一张卡内部天然连续；此时再跑跨卡片平均（UV1.x 顶端位置平滑 / F5 普通接触焊接）只会把
    //   邻片参数灌进刚性叶片刻，制造同一片叶内部的跳变：表现为茎秆-子叶分离、茎秆中段扭曲
    //   （Desert_Cotton_02/03/06/08、Lady_Fern 各族均可复现）。
    //   因此卡片模式下：跳过 UV1.x 位置平滑，F5 只焊来源结构接缝对；任何碎片未命中卡片（回退）
    //   时退回旧逻辑，保证裁切网格接缝不退化。
    struct FLayerMotion {
      FHerbWindBinding Binding;
      float Position=0.f, Direction=0.f, Ripple=0.f;
      int32 ChildPosition=0, ChildDirection=0;
    };
    const auto PrepareLayers = [&](const TArray<FHerbWindBinding>& Bindings,TArray<FLayerMotion>& Baked) {
      TMap<FVector3f,float> PrimaryDirections;
      TMap<FVector3f,int32> SecondaryDirections;
      Baked.Reserve(Bindings.Num());
      for (const auto& B : Bindings) {
        auto& M=Baked.AddDefaulted_GetRef(); M.Binding=B;
        M.Position=PackAt(B.Primary.Tip);
        const FVector3f Primary=B.Primary.Delta();
        if (const float* Previous=PrimaryDirections.Find(Primary)) M.Direction=*Previous;
        else {
          M.Direction=AssetHivePlantWind::PackDirection(Primary,false);
          PrimaryDirections.Add(Primary,M.Direction);
        }
        if (B.Secondary.Length() > SMALL_NUMBER) {
          M.ChildPosition=AssetHivePlantWind::ToUV3Code(PackAt(B.Secondary.Base),
              DecodeBounds.Min.X, DecodeBounds.Max.X-DecodeBounds.Min.X, AssetHivePlantWind::UV3CodeMax);
          const FVector3f Secondary=B.Secondary.Delta();
          if (const int32* Previous=SecondaryDirections.Find(Secondary)) M.ChildDirection=*Previous;
          else {
            M.ChildDirection=DecodeBounds.EncodeDirection(Secondary);
            SecondaryDirections.Add(Secondary,M.ChildDirection);
          }
        }
        M.Ripple=B.bTerminal ? AssetHivePlantWind::PackGrassRippleWeight(B.Blade.Base) : 0.f;
      }
    };
    TArray<FLayerMotion> LayerPieces, LayerCards;
    if (bUseCardReference) PrepareLayers(CardReference->LayerBindings,LayerCards);
    if (Style==EPlantSyntheticWind::Herb && (LayerCards.IsEmpty() || MeshCardFallbackIslands>0)) {
      TArray<FHerbWindBinding> Bindings;
      BindHerbWindHierarchy(*Mesh,IslandParameters,Bindings);
      PrepareLayers(Bindings,LayerPieces);
    }
    const bool bCardRigidField = bUseCardReference && MeshCardFallbackIslands == 0;
    TArray<FVector3f> ContactDirection;
    TArray<FVector3f> ContactTip;
    TArray<float> ContactWeight;
    TArray<float> ContactRipple;
    TArray<uint8> ContactBlended;
    TArray<uint8> SeamWelded;
    int32 ContactBlendedVertices = 0;
    int32 SeamWeldedVertices = 0;
    // 卡片参考模式（不透明裁切网格）下 F5 以卡片为风单元，结构对集合同步切换到来源结构。
    bool bCardUnitMode = false;
    {
      TArray<FVector3f> VertexPositions;
      TArray<int32> VertexWindUnit;
      VertexPositions.SetNumUninitialized(VertexCount);
      VertexWindUnit.SetNumUninitialized(VertexCount);
      // 全部初始化：无 Source 的顶点会走 INDEX_NONE 分支，不参与焊接，但平滑扫描仍会读到。
      ContactDirection.Init(FVector3f::ZeroVector, VertexCount);
      ContactTip.Init(FVector3f::ZeroVector, VertexCount);
      ContactWeight.Init(0.0f, VertexCount);
      ContactRipple.Init(0.0f, VertexCount);
      ContactBlended.Init(0, VertexCount);
      SeamWelded.Init(0, VertexCount);
      for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
        VertexPositions[VertexIndex] = Positions[FVertexID(VertexIndex)];
        const int32 IslandIndex = IslandParameters.IslandOfVertex[VertexIndex];
        const int32 CardIndex =
            IslandResolvedCardIndex.IsValidIndex(IslandIndex)
                ? IslandResolvedCardIndex[IslandIndex]
                : INDEX_NONE;
        const FPlantWindIsland *Source =
            (CardIndex != INDEX_NONE && PackedCards.IsValidIndex(CardIndex))
                ? &PackedCards[CardIndex]
                : (Islands.IsValidIndex(IslandIndex) ? &Islands[IslandIndex]
                                                     : nullptr);
        if (!Source) {
          VertexWindUnit[VertexIndex] = INDEX_NONE;
          continue;
        }
        // F5 的风单元必须与「风属性来源」同口径：
        //   - 卡片参考模式（不透明裁切网格）：属性取自来源结构簇=卡片 -> 风单元也用卡片索引；
        //     裁切网格自身的 F1–F6 结构只用于几何统计，若拿它当风单元，结构接缝对不上属性跳变位置，
        //     茎秆-子叶等铰接处在高权重区漏焊 -> branch1 拉扯。
        //   - 无参考：风单元 = Fern 结构簇（逐片回退时 = 连通片），与 StructuralClusterPairs 同口径。
        const int32 ClusterIndex =
            FernStructure.ClusterOfIsland.IsValidIndex(IslandIndex)
                ? FernStructure.ClusterOfIsland[IslandIndex]
                : INDEX_NONE;
        const bool bUseCardUnit =
            bUseCardReference && CardIndex != INDEX_NONE &&
            PackedCards.IsValidIndex(CardIndex);
        if (bUseCardUnit) {
          bCardUnitMode = true;
        }
        VertexWindUnit[VertexIndex] =
            bUseCardUnit
                ? CardIndex
                : (ClusterIndex != INDEX_NONE
                       ? ClusterIndex
                       : (CardIndex != INDEX_NONE ? CardIndex
                                                  : Islands.Num() + IslandIndex));
        ContactDirection[VertexIndex] =
            AssetHivePlantWind::DecodeDirection(Source->PackedDirection);
        ContactTip[VertexIndex] = Source->WindPosition;
        const float Projection = FVector3f::DotProduct(
            VertexPositions[VertexIndex] - Source->BasePosition, Source->Direction);
        const float WeightSpan =
            FMath::Max(Source->MaxProjection, MinPlantWindWeightSpan);
        const float FrondWeight =
            FMath::Clamp(Projection / WeightSpan, 0.0f, 1.0f);
        ContactWeight[VertexIndex] = FrondWeight;
        ContactRipple[VertexIndex] = Source->RippleWeight * FrondWeight;
      }
      // (1) UV1.x 顶端位置平滑（保持既有行为）
      if (ContactBlendRadius > 0.0f && !bCardRigidField) {
        TMap<FIntVector, TArray<int32>> ContactGrid;
        ContactGrid.Reserve(VertexCount);
        const float Cell = FMath::Max(ContactBlendRadius, 1e-3f);
        const float RadiusSquared = ContactBlendRadius * ContactBlendRadius;
        for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex) {
          const FVector3f Position = VertexPositions[VertexIndex];
          const FIntVector Key(FMath::FloorToInt(Position.X / Cell),
                               FMath::FloorToInt(Position.Y / Cell),
                               FMath::FloorToInt(Position.Z / Cell));
          float SumWeight = 1.0f;
          FVector3f SumTip = ContactTip[VertexIndex];
          FVector3f SumDirection = ContactDirection[VertexIndex];
          float SumRipple = ContactRipple[VertexIndex];
          float SumUnitWeight = ContactWeight[VertexIndex];
          int32 NeighborCount = 0;
          for (int32 OffsetX = -1; OffsetX <= 1; ++OffsetX) {
            for (int32 OffsetY = -1; OffsetY <= 1; ++OffsetY) {
              for (int32 OffsetZ = -1; OffsetZ <= 1; ++OffsetZ) {
                const TArray<int32> *Bucket =
                    ContactGrid.Find(Key + FIntVector(OffsetX, OffsetY, OffsetZ));
                if (!Bucket) {
                  continue;
                }
                for (const int32 OtherVertex : *Bucket) {
                  if (VertexWindUnit[OtherVertex] == VertexWindUnit[VertexIndex]) {
                    continue;
                  }
                  const float DistanceSquared = FVector3f::DistSquared(
                      Position, VertexPositions[OtherVertex]);
                  if (DistanceSquared > RadiusSquared) {
                    continue;
                  }
                  const float NeighborWeight =
                      1.0f - FMath::Sqrt(DistanceSquared) / ContactBlendRadius;
                  SumWeight += NeighborWeight;
                  SumTip += ContactTip[OtherVertex] * NeighborWeight;
                  if (bLegacyContactBlend) {
                    // 旧路径（无 F5 结构）：方向 / ripple / 权重一并平均。
                    FVector3f OtherDirection = ContactDirection[OtherVertex];
                    if (FVector3f::DotProduct(OtherDirection,
                                              ContactDirection[VertexIndex]) < 0.0f) {
                      OtherDirection = -OtherDirection;
                    }
                    SumDirection += OtherDirection * NeighborWeight;
                    SumRipple += ContactRipple[OtherVertex] * NeighborWeight;
                    SumUnitWeight += ContactWeight[OtherVertex] * NeighborWeight;
                  }
                  NeighborCount += 1;
                }
              }
            }
          }
          if (NeighborCount > 0) {
            ContactTip[VertexIndex] = SumTip / SumWeight;
            if (bLegacyContactBlend) {
              const FVector3f AveragedDirection = SumDirection.GetSafeNormal();
              if (!AveragedDirection.IsNearlyZero()) {
                ContactDirection[VertexIndex] = AveragedDirection;
              }
              ContactRipple[VertexIndex] = SumRipple / SumWeight;
              ContactWeight[VertexIndex] = SumUnitWeight / SumWeight;
            }
            ContactBlended[VertexIndex] = 1;
            ContactBlendedVertices += 1;
          }
          ContactGrid.FindOrAdd(Key).Add(VertexIndex);
        }
      }
      // (2) 接缝处理：
      //   - 卡片刚性场（碎片全命中卡片）：不做任何接缝平均。卡片映射已经保证每个碎片取到唯一
      //     一张卡片的连续场（方向逐卡常量、权重为沿轴投影比例），跨卡相邻碎片的方向本身也一致
      //     （实测跨接缝位移差 0.002~0.024）。此处若再做窄带跨卡平均，会在等化带边缘造出
      //     0.35~0.4 的权重跳变与 20°~40° 的方向跳变，把位移差放大到 0.44~0.93 —— 这正是
      //     "蕨类茎秆与叶片分离、Cotton 整株蠕虫状"的来源，详见 EqualizePlantWindCardSeams 注释。
      //   - 非刚性：跑既有 F5（结构接缝无条件，普通接触仅低权重区）。
      if (bCardRigidField) {
        SeamWeldedVertices = 0;
        UE_LOG(LogTemp, Warning,
               TEXT("AssetHive import: %s 合成风卡片模式：碎片全命中卡片，跳过跨卡接缝平均（方向/权重/ripple 全部取卡片原值）"),
               *StaticMesh->GetName());
      } else if (bFernSeamBlend) {
        const TSet<uint64> &StructuralPairs =
            (bCardUnitMode && CardReference != nullptr)
                ? CardReference->StructuralCardPairs
                : FernStructure.StructuralClusterPairs;
        SeamWeldedVertices = AssetHivePlantWind::BlendPlantWindSeams(
            VertexCount, VertexPositions, VertexWindUnit, /*ClusterOfUnit=*/nullptr,
            StructuralPairs, FernStructure.StructuralSeams,
            FernStructure.ContactDistance, ContactDirection, ContactWeight,
            ContactRipple, SeamWelded,
            /*NonStructuralTipWeightLimit=*/0.7f, /*bBlendExplicitSeams=*/true,
            /*TouchDistance=*/FernStructure.JoinDistance);
      }
    }
    // 裁切模型和低 LOD 共用 LOD0 风场；锚点与方向属于离散编码，不能插值。
    // Only scalar weights may be interpolated, on original triangles of that card.
    using FSourcePoint = AssetHivePlantWind::FPlantWindCardSurface::FSourcePoint;
    TArray<FSourcePoint> CutSourcePoints;
    if (bUseCardReference && (bOpaqueCut || (LodIndex > 0 && CardReference->bFromLayerFile)) &&
        !CardReference->Surface.TriangleUVs.IsEmpty() && UVs.GetNumChannels() > 0) {
      const int32 ProjectedBefore=ProjectedCutCorners, FallbackBefore=FallbackCutCorners;
      const auto& Surface = CardReference->Surface;
      CutSourcePoints.SetNum(Mesh->VertexInstances().GetArraySize());
      TMap<TPair<FVertexInstanceID,int32>,FVertexInstanceID> SplitCorners;
      for (const FPolygonID Polygon : Mesh->Polygons().GetElementIDs()) {
        const auto Triangles = Mesh->GetPolygonTriangles(Polygon);
        if (Triangles.IsEmpty()) continue;
        // FBX is triangulated. For an n-gon use the largest interior triangle.
        FTriangleID Interior = Triangles[0];
        double MaxArea = -1.;
        for (const FTriangleID T : Triangles) {
          const auto V = Mesh->GetTriangleVertices(T);
          const double Area = FVector3d::CrossProduct(FVector3d(Positions[V[1]]-Positions[V[0]]),
                                                     FVector3d(Positions[V[2]]-Positions[V[0]])).SquaredLength();
          if (Area > MaxArea) { MaxArea = Area; Interior = T; }
        }
        const auto Corners = Mesh->GetTriangleVertexInstances(Interior);
        FVector3f P[3]; FVector2f TextureUV[3]; FSourcePoint CornerHits[3];
        for (int32 K=0; K<3; ++K) {
          P[K] = Positions[Mesh->GetVertexInstanceVertex(Corners[K])];
          TextureUV[K] = UVs.Get(Corners[K],0);
        }
        const int32 Island = IslandParameters.IslandOfVertex[Mesh->GetVertexInstanceVertex(Corners[0]).GetValue()];
        const int32 IslandCard = IslandResolvedCardIndex.IsValidIndex(Island) ? IslandResolvedCardIndex[Island] : INDEX_NONE;
        const int32 FaceCard = Surface.ResolveCutFace(P,TextureUV,IslandCard,CornerHits);
        const auto Perimeter = Mesh->GetPolygonVertexInstances<TInlineAllocator<4>>(Polygon);
        for (int32 K=0; K<Perimeter.Num(); ++K) {
          const FVertexInstanceID Original = Perimeter[K];
          FVertexInstanceID VI = Original;
          const FVertexID Vertex = Mesh->GetVertexInstanceVertex(Original);
          if (CutSourcePoints[Original.GetValue()].bAssigned && CutSourcePoints[Original.GetValue()].Card != FaceCard) {
            // A welded FBX corner shared by different source cards needs a wind UV seam.
            const TPair<FVertexInstanceID,int32> Key(Original,FaceCard);
            if (const auto* Existing = SplitCorners.Find(Key)) {
              VI = *Existing;
            } else {
              VI = Mesh->CreateVertexInstance(Vertex);
              Attributes.GetVertexInstanceNormals()[VI] = Attributes.GetVertexInstanceNormals()[Original];
              Attributes.GetVertexInstanceTangents()[VI] = Attributes.GetVertexInstanceTangents()[Original];
              Attributes.GetVertexInstanceBinormalSigns()[VI] = Attributes.GetVertexInstanceBinormalSigns()[Original];
              Attributes.GetVertexInstanceColors()[VI] = Attributes.GetVertexInstanceColors()[Original];
              for (int32 Channel=0; Channel<UVs.GetNumChannels(); ++Channel) UVs.Set(VI,Channel,UVs.Get(Original,Channel));
              SplitCorners.Add(Key,VI);
              if (!CutSourcePoints.IsValidIndex(VI.GetValue())) CutSourcePoints.SetNum(VI.GetValue()+1);
            }
            Mesh->SetPolygonVertexInstance(Polygon,K,VI);
          }
          auto& Hit = CutSourcePoints[VI.GetValue()];
          if (!Hit.bAssigned) {
            if (Triangles.Num() == 1) Hit = CornerHits[K];
            else if (FaceCard != INDEX_NONE) Hit = Surface.ProjectCutPoint(Positions[Vertex],UVs.Get(VI,0),FaceCard,FaceCard);
            Hit.Card = FaceCard;
            Hit.bAssigned = true;
          }
        }
      }
      for (const auto VI : Mesh->VertexInstances().GetElementIDs()) {
        if (CutSourcePoints[VI.GetValue()].Triangle != INDEX_NONE) ++ProjectedCutCorners;
        else ++FallbackCutCorners;
      }
      UE_LOG(LogTemp, Display, TEXT("AssetHive wind %s LOD%d: %d source corners reuse LOD0 weights, %d use card fallback"),
             *StaticMesh->GetName(), LodIndex, ProjectedCutCorners-ProjectedBefore, FallbackCutCorners-FallbackBefore);
    }
    TSet<int32> FixedLodRootCorners;
    if (LodIndex>0 && !bOpaqueCut && bUseCardReference && CardReference->bFromLayerFile && !CutSourcePoints.IsEmpty()) {
      TArray<int32> SourceCards;
      SourceCards.Init(INDEX_NONE,CutSourcePoints.Num());
      for (int32 I=0; I<CutSourcePoints.Num(); ++I)
        if (CutSourcePoints[I].bAssigned) SourceCards[I]=CutSourcePoints[I].Card;
      FixedLodRootCorners=PlantWindFixedLodRootEdgeCorners(*Mesh,*CardReference,SourceCards);
      if (!FixedLodRootCorners.IsEmpty())
        UE_LOG(LogTemp,Display,TEXT("AssetHive wind %s LOD%d: %d corners retain the original fixed root edge"),
            *StaticMesh->GetName(),LodIndex,FixedLodRootCorners.Num());
    }
    if (UVs.GetNumChannels() < RequiredChannels) {
      UVs.SetNumChannels(RequiredChannels);
    }
    for (const FVertexInstanceID VertexInstanceID :
         Mesh->VertexInstances().GetElementIDs()) {
      const FVertexID VertexID = Mesh->GetVertexInstanceVertex(VertexInstanceID);
      const int32 VertexIndex = VertexID.GetValue();
      const int32 VertexIslandIndex =
          IslandParameters.IslandOfVertex.IsValidIndex(VertexIndex)
              ? IslandParameters.IslandOfVertex[VertexIndex]
              : INDEX_NONE;
      const FSourcePoint* Hit = CutSourcePoints.IsValidIndex(VertexInstanceID.GetValue()) ? &CutSourcePoints[VertexInstanceID.GetValue()] : nullptr;
      const bool bHasSourceFace = Hit && Hit->Triangle != INDEX_NONE;
      const int32 VertexCardIndex = Hit && Hit->bAssigned ? Hit->Card :
          IslandResolvedCardIndex.IsValidIndex(VertexIslandIndex)
              ? IslandResolvedCardIndex[VertexIslandIndex]
              : INDEX_NONE;
      if (!LayerCards.IsEmpty() || !LayerPieces.IsEmpty()) {
        const auto* M=LayerCards.IsValidIndex(VertexCardIndex) ? &LayerCards[VertexCardIndex] :
            (LayerPieces.IsValidIndex(VertexIslandIndex) ? &LayerPieces[VertexIslandIndex] : nullptr);
        const auto P=Positions[VertexID];
        float Weight=0.f, ChildWeight=0.f, Ripple=0.f;
        if (M) {
          const auto& B=M->Binding;
          const auto WeightsAt = [&](const FVector3f& Position) {
            const float Primary = B.PrimaryAttachment < 0.f ? B.Primary.Along(Position) : B.PrimaryAttachment;
            const float Child = B.SecondaryAttachment < 0.f ? B.Secondary.Along(Position) : B.SecondaryAttachment;
            const float Root = B.RootOuter > 0.f ? FMath::SmoothStep(B.RootInner, B.RootOuter, FVector3f::Dist(Position, B.RootContact)) : 1.f;
            return Root * FVector3f(B.Primary.PrimaryWeight(Primary),
                             .64f * FMath::SmoothStep(.035f,1.f,Child),
                             M->Ripple * FMath::SmoothStep(.30f,1.f,B.Blade.Along(Position)));
          };
          FVector3f Weights = FVector3f::ZeroVector;
          if (bHasSourceFace) {
            const auto& Surface = CardReference->Surface;
            for (int32 K=0; K<3; ++K) {
              Weights += Hit->Barycentric[K] * WeightsAt(Surface.Positions[Surface.TriangleIndices[3*Hit->Triangle+K]]);
            }
            // 新角点可能落在原三角形内部的固定根区；角点权重插值不能冲破原有根部约束。
            if (B.RootOuter > 0.f) {
              const float Root = FMath::SmoothStep(B.RootInner, B.RootOuter, FVector3f::Dist(P, B.RootContact));
              Weights.X = FMath::Min(Weights.X, .70f * Root);
              Weights.Y = FMath::Min(Weights.Y, .64f * Root);
              Weights.Z = FMath::Min(Weights.Z, M->Ripple * Root);
            }
          } else {
            Weights = WeightsAt(P);
          }
          if (FixedLodRootCorners.Contains(VertexInstanceID.GetValue())) Weights=FVector3f::ZeroVector;
          Weight = Weights.X; ChildWeight = Weights.Y; Ripple = Weights.Z;
        }
        UVs.Set(VertexInstanceID,1,FVector2f(M ? M->Position : 0.f,M ? M->Direction : 0.f));
        UVs.Set(VertexInstanceID,2,FVector2f(Weight,Ripple));
        if (bWriteBranch2)
          UVs.Set(VertexInstanceID,3,AssetHivePlantWind::EncodeUV3(M ? M->ChildPosition : 0,M ? M->ChildDirection : 0,
              AssetHivePlantWind::ToUV3Code(ChildWeight,DecodeBounds.Min.Z,DecodeBounds.Max.Z-DecodeBounds.Min.Z,AssetHivePlantWind::UV3WeightCodeMax), Ripple));
        continue;
      }
      const FPlantWindIsland *Source = nullptr;
      if (VertexCardIndex != INDEX_NONE &&
          PackedCards.IsValidIndex(VertexCardIndex)) {
        Source = &PackedCards[VertexCardIndex];
      } else if (Islands.IsValidIndex(VertexIslandIndex)) {
        Source = &Islands[VertexIslandIndex];
      }
      if (!Source) {
        continue;
      }
      const float Projection = FVector3f::DotProduct(
          Positions[VertexID] - Source->BasePosition, Source->Direction);
      const float WeightSpan =
          FMath::Max(Source->MaxProjection, MinPlantWindWeightSpan);
      const float FrondWeight =
          FMath::Clamp(Projection / WeightSpan, 0.0f, 1.0f);
      const float Height = FMath::Clamp((Positions[VertexID].Z - WindBoundsMin.Z) / WindBoundsHeight, 0.f, 1.f);
      const float RootMask = FMath::SmoothStep(0.f, 0.10f, Height);
      float PackedPosition = Source->PackedPosition;
      float PackedDirection = Source->PackedDirection;
      float BlendedRippleWeight = FMath::Clamp(Source->RippleWeight * FrondWeight, 0.0f, 1.0f);
      const bool bContactBlended =
          ContactBlended.IsValidIndex(VertexIndex) &&
          ContactBlended[VertexIndex] != 0;
      const bool bSeamWelded =
          SeamWelded.IsValidIndex(VertexIndex) && SeamWelded[VertexIndex] != 0;
      const bool bAttributeBlended =
          bSeamWelded || (bLegacyContactBlend && bContactBlended);
      if (bContactBlended) {
        // UV1.x：接缝两侧顶端位置平滑（保持既有行为）。
        PackedPosition = PackAt(ContactTip[VertexIndex]);
      }
      if (bAttributeBlended) {
        // F5（或旧版贴合带平均）：方向 / 沿轴权重 / ripple 与相邻风单元对齐
        PackedDirection = AssetHivePlantWind::PackDirectionNear(
            ContactDirection[VertexIndex], Source->PackedDirection);
        // F5's welded axial weight also feeds the final per-form envelope.
        BlendedRippleWeight = FMath::Clamp(ContactRipple[VertexIndex], 0.0f, 1.0f);
      }
      const float Axial = bAttributeBlended ? FMath::Clamp(ContactWeight[VertexIndex], 0.f, 1.f) : FrondWeight;
      float Weight = 0.f;
      switch (Style) {
        case EPlantSyntheticWind::Branch1:
          // The local blade base follows Shared. Short blades can still bend at their own tips.
          Weight = FMath::SmoothStep(.07f, .27f, Height) * FMath::SmoothStep(.08f, .96f, Axial) *
              FMath::Lerp(.10f, .87f, FMath::SmoothStep(.20f, .90f, Height));
          break;
        case EPlantSyntheticWind::Branch1Branch2UV3:
          Weight = RootMask * (0.16f + 0.13f * Height + 0.16f * Axial);
          break;
        case EPlantSyntheticWind::Tree:
          // Keep the lower trunk stiff. Lateral branches increasingly follow the crown.
          Weight = FMath::SmoothStep(0.12f, 0.43f, Height) * (0.16f + 0.21f * Height + 0.22f * Axial);
          break;
        case EPlantSyntheticWind::GroundCover:
          Weight = FMath::Lerp(1.f, RootMask, CoverHeightBlend) * Axial * Axial;
          break;
        case EPlantSyntheticWind::Fern:
          Weight = RootMask * FMath::Lerp(Height, Axial, 0.5f);
          break;
        case EPlantSyntheticWind::Palm: {
          const float RachisDistance = FVector3f::DotProduct(Positions[VertexID] - Source->SupportBase, Source->SupportDirection);
          const float RachisWeight = FMath::Clamp(RachisDistance / Source->SupportSpan, 0.f, 1.f);
          Weight = RootMask * (0.25f * FMath::SmoothStep(0.15f, 0.65f, Height) + 0.12f * RachisWeight);
          BlendedRippleWeight *= RootMask * FMath::SmoothStep(0.55f, 1.f, RachisWeight);
          break;
        }
        default: break;
      }
      UVs.Set(VertexInstanceID, 1, FVector2f(PackedPosition, PackedDirection));
      UVs.Set(VertexInstanceID, 2, FVector2f(Weight, BlendedRippleWeight));
      if (bWriteBranch2) {
        // The child is carried by Branch1 even when its own weight is zero at attachment.
        const float ChildSupport = Style == EPlantSyntheticWind::Tree ? FMath::SmoothStep(0.2f, 0.7f, Height) : RootMask;
        const float ChildPeak = Style == EPlantSyntheticWind::Palm ? 0.89f : Style == EPlantSyntheticWind::Tree ? 0.80f : 0.64f;
        const float ChildWeight = ChildSupport * Axial * ChildPeak;
        const int32 WeightCode = FMath::RoundToInt(ChildWeight * AssetHivePlantWind::UV3WeightCodeMax);
        UVs.Set(VertexInstanceID, 3, AssetHivePlantWind::EncodeUV3(Source->PositionCode, Source->DirectionCode, WeightCode, BlendedRippleWeight));
      }
    }

    StaticMesh->GetSourceModel(LodIndex).BuildSettings.bUseFullPrecisionUVs = true;
    StaticMesh->CommitMeshDescription(LodIndex);
    ProcessedLods += 1;
    TotalIslands += Islands.Num();
    TotalIslandsBeforeWeld += IslandParameters.IslandsBeforeWeld;
    TotalWeldMergedVertices += IslandParameters.WeldMergedVertices;
    TotalVertices += VertexCount;
    TotalContactBlendedVertices += ContactBlendedVertices;
    TotalSeamWeldedVertices += SeamWeldedVertices;
    if (MergeMode == EPlantWindFrondMergeMode::ConnectedCluster &&
        FernStructure.ClusterCount > 0) {
      TotalFernClusters += FernStructure.ClusterCount;
      TotalFernRachis += FernStructure.RachisCount;
      TotalFernCandidatePairs += FernStructure.CandidatePairCount;
      TotalFernMergedPairs += FernStructure.MergedPairCount;
      TotalFernRejectedSpan += FernStructure.RejectedBySpan;
      TotalFernRejectedRachis += FernStructure.RejectedByRachisCapacity;
      TotalFernStructuralSeams += FernStructure.StructuralSeams.Num();
      if (FernStructure.bFallbackPerIsland) {
        TotalFernFallbackLods += 1;
      }
    }
    if (bUseFronds) {
      TotalConsolidatedFronds += FrondParameters.ConsolidatedFrondCount;
      TotalFrondMergedIslands +=
          FMath::Max(0, IslandParameters.Num() - FrondParameters.Num());
      TotalJoinDistanceMax =
          FMath::Max(TotalJoinDistanceMax, FrondParameters.JoinDistance);
    }
  }

  if (ProcessedLods == 0) {
    return false;
  }
  // Report which geometry supplied the axial weights on a cut mesh.
  const FString CardSummary =
      bUseCardReference
          ? (MergeMode == EPlantWindFrondMergeMode::FrondLike
                 ? FString::Printf(
                       TEXT("；权重按原叶轴和株高推导，UV0 迁移 %d 个顶点"),
                       TotalUVMigratedVertices)
                 : FString::Printf(
                       TEXT("；权重按原始卡片推导，UV0 迁移 %d 个顶点"),
                       TotalUVMigratedVertices))
          : FString();
  // UE5 的 FString::Printf 使用 TCheckedFormatString，格式串必须是编译期字面量，
  // 不能是三元表达式——Fern / Grass 两种文案分开调用。
  if (ProjectedCutCorners + FallbackCutCorners > 0) {
    UE_LOG(LogTemp, Display, TEXT("AssetHive wind %s: %d source corners bound to source triangles, %d used card fallback"),
           *StaticMesh->GetName(), ProjectedCutCorners, FallbackCutCorners);
  }
  FString FrondSummary;
  if (TotalConsolidatedFronds > 0) {
    if (MergeMode == EPlantWindFrondMergeMode::ConnectedCluster) {
      FrondSummary = FString::Printf(
          TEXT("；叶轴结构簇 %d 个（连通片 %d 个，rachis %d 条；候选边 %d，合并 %d，拒(跨度) %d，拒(rachis>2) %d，逐片回退 LOD %d 个；同簇共享锚点/方向/沿轴权重，簇间独立相位）"),
          TotalFernClusters, TotalIslands, TotalFernRachis, TotalFernCandidatePairs,
          TotalFernMergedPairs, TotalFernRejectedSpan, TotalFernRejectedRachis,
          TotalFernFallbackLods);
    } else {
      FrondSummary = FString::Printf(
          TEXT("；叶轴风单元 %d 个（%d 个连通片并入，单元内共享锚点和方向，权重综合叶轴与株高）"),
          TotalConsolidatedFronds, TotalFrondMergedIslands);
    }
  }
  OutSummary = FString::Printf(
      TEXT("%s: 合成 SpeedTree 风 (%s) LOD %d 个 / 连通片 %d 个（位置焊接前 %d，合并重复顶点 %d 个）/ 顶点 %d 个%s%s"),
      *StaticMesh->GetName(), PlantSyntheticWindName(Style), ProcessedLods,
      TotalIslands, TotalIslandsBeforeWeld, TotalWeldMergedVertices, TotalVertices,
      *CardSummary, *FrondSummary);
  UE_LOG(LogTemp, Display, TEXT("AssetHive import: %s"), *OutSummary);
  if (TotalConsolidatedFronds > 0) {
    if (MergeMode == EPlantWindFrondMergeMode::ConnectedCluster) {
      UE_LOG(LogTemp, Warning,
             TEXT("AssetHive import: %s 合成风叶轴分组：%d 个叶片风单元（%d 个连通片归入叶片；core 近重合阈值 %.2fcm，同片叶共享锚点/方向/沿轴权重，叶片间独立运动）"),
             *StaticMesh->GetName(), TotalConsolidatedFronds, TotalFrondMergedIslands,
             TotalJoinDistanceMax);
    } else {
      UE_LOG(LogTemp, Warning,
             TEXT("AssetHive import: %s 合成风 frond 分组：%d 个叶片簇（%d 个连通片并入；叶轴与子叶共享锚点/方向/沿轴权重）"),
             *StaticMesh->GetName(), TotalConsolidatedFronds, TotalFrondMergedIslands);
    }
  }
  if (bUseCardReference) {
    // Display 级别在项目日志中被过滤，这里用 Warning 保证排查可见（每个网格一行）。
    UE_LOG(LogTemp, Warning,
           TEXT("AssetHive import: %s 合成风卡片映射（UV0 迁移 %d 个顶点）：连通片命中 %d/%d（回退 %d 个），顶点命中 %d/%d（原始命中 %d 个，使用卡片 %d 张，最近点最大距离 %.3f cm）"),
           *StaticMesh->GetName(), TotalUVMigratedVertices,
           TotalCardMappedIslands,
           TotalCardMappedIslands + TotalCardFallbackIslands,
           TotalCardFallbackIslands, TotalCardMappedVertices,
           TotalCardMappedVertices + TotalCardFallbackVertices, RawCardHitVertices,
           UsedCards.Num(), MaxCardMatchDistance);
    UE_LOG(LogTemp, Warning,
           TEXT("AssetHive import: %s 合成风一致性：近距匹配阈值 %.3f cm，合并为 %d 组（最大 %d 个碎片），跨片统一卡片 %d 个碎片；组规模上限 %d（按预设），放弃合并 %d 次"),
        *StaticMesh->GetName(), TotalNearCardDistance, TotalConsistencyGroups,
        TotalConsistencyMaxGroupIslands, TotalConsistencyMergedIslands,
        PlantWindConsistencyGroupCap(MergeMode), TotalConsistencyCappedUnions);
  }
  // 逐角拆分的源网格（例如不透明裁切导出的 FBX）会在焊接前后出现数量级差异，明确告警，
  // 便于后续排查“每个三角形一片”造成的合成风顶点撕裂。
  if (TotalContactBlendedVertices > 0 || TotalSeamWeldedVertices > 0) {
    UE_LOG(LogTemp, Warning,
           TEXT("AssetHive import: %s 合成风接缝处理：F5 焊接 %d 个顶点（结构顶点对 %d 个），UV1.x 顶端位置平滑 %d 个顶点"),
           *StaticMesh->GetName(), TotalSeamWeldedVertices, TotalFernStructuralSeams,
           TotalContactBlendedVertices);
  }
  if (TotalIslandsBeforeWeld > TotalIslands * 4) {
    UE_LOG(LogTemp, Warning,
           TEXT("AssetHive import: %s 源网格顶点逐角拆分（重复顶点 %d 个），已按位置焊接后写入合成风数据：连通片 %d -> %d"),
           *StaticMesh->GetName(), TotalWeldMergedVertices, TotalIslandsBeforeWeld,
           TotalIslands);
  }
  return true;
}

// Nanite 的渲染 LOD0 可能已是简化后的回退网格。凸包只使用构建前的源数据。
static const FMeshDescription *Get3DAssetCollisionSource(UStaticMesh &Mesh) {
  const FMeshDescription *LOD0 =
      Mesh.GetNumSourceModels() > 0 ? Mesh.GetMeshDescription(0) : nullptr;
  if (LOD0 && GetMutableNaniteSettings(&Mesh)->bEnabled &&
      Mesh.IsHiResMeshDescriptionValid()) {
    const FMeshDescription *HiRes = Mesh.GetHiResMeshDescription();
    // 与 UE Nanite 构建一致，高精度源的分区不能多于 LOD0。
    if (HiRes && !HiRes->IsEmpty() &&
        HiRes->PolygonGroups().Num() <= LOD0->PolygonGroups().Num()) {
      return HiRes;
    }
  }
  return LOD0;
}

static void Collect3DAssetCollisionGeometry(
    const FMeshDescription &Source, const FMeshSectionInfoMap &Sections,
    const FVector3f &BuildScale, TArray<FVector3f> &Vertices,
    TArray<uint32> &Indices) {
  const auto Positions = Source.GetVertexPositions();
  Vertices.Reset(Source.Vertices().Num());
  Indices.Reset(Source.Triangles().Num() * 3);
  // 源顶点 ID 可不连续。仅收集启用碰撞的面所使用的点，避免其他分区扩大分解范围。
  TArray<int32> Remap;
  Remap.Init(INDEX_NONE, Source.Vertices().GetArraySize());
  int32 SectionIndex = 0;
  for (const FPolygonGroupID Group : Source.PolygonGroups().GetElementIDs()) {
    if (!Sections.Get(0, SectionIndex++).bEnableCollision) {
      continue;
    }
    for (const FTriangleID Triangle : Source.GetPolygonGroupTriangles(Group)) {
      const auto Corners = Source.GetTriangleVertices(Triangle);
      const FVector3f Points[] = {Positions[Corners[0]] * BuildScale,
                                 Positions[Corners[1]] * BuildScale,
                                 Positions[Corners[2]] * BuildScale};
      if (Points[0].ContainsNaN() || Points[1].ContainsNaN() || Points[2].ContainsNaN() ||
          FVector3f::CrossProduct(Points[1] - Points[0], Points[2] - Points[0]).IsZero()) {
        continue;
      }
      for (int32 Corner = 0; Corner < 3; ++Corner) {
        int32 &Index = Remap[Corners[Corner].GetValue()];
        if (Index == INDEX_NONE) {
          Index = Vertices.Add(Points[Corner]);
        }
        Indices.Add(static_cast<uint32>(Index));
      }
    }
  }
}

static bool Generate3DAssetSourceCollision(UStaticMesh &Mesh) {
  const FMeshDescription *Source = Get3DAssetCollisionSource(Mesh);
  if (!Source || Source->IsEmpty()) {
    return false;
  }
  const FVector BuildScale = Mesh.GetSourceModel(0).BuildSettings.BuildScale3D;
  TArray<FVector3f> Vertices;
  TArray<uint32> Indices;
  Collect3DAssetCollisionGeometry(*Source, Mesh.GetSectionInfoMap(),
                                  FVector3f(BuildScale), Vertices, Indices);
  if (Indices.IsEmpty()) {
    return false;
  }
  Mesh.CreateBodySetup();
  UBodySetup *BodySetup = Mesh.GetBodySetup();
  BodySetup->Modify();
  BodySetup->RescaleSimpleCollision(BuildScale);
  // 对齐静态网格编辑器 SConvexDecomposition 的默认值。
  constexpr uint32 HullCount = 4;
  constexpr int32 MaxHullVerts = 16;
  constexpr uint32 HullPrecision = 100000;
  DecomposeMeshToHulls(BodySetup, Vertices, Indices, HullCount, MaxHullVerts, HullPrecision);
  if (BodySetup->AggGeom.ConvexElems.IsEmpty()) {
    return false;
  }
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 7
  Mesh.bCustomizedCollision = true;
#else
  Mesh.SetCustomizedCollision(true);
#endif
  UE_LOG(LogTemp, Display,
         TEXT("AssetHive: %s source collision: %d triangles, %d convex hulls"),
         *Mesh.GetName(), Indices.Num() / 3, BodySetup->AggGeom.ConvexElems.Num());
  return true;
}

static void Configure3DAssetCollision(UStaticMesh *StaticMesh) {
  if (!StaticMesh) {
    return;
  }
  FStaticMeshCompilingManager::Get().FinishCompilation({StaticMesh});
  UBodySetup *BodySetup = StaticMesh->GetBodySetup();
  const bool bHasCollision =
      BodySetup && BodySetup->AggGeom.GetElementCount() > 0;
  if (!bHasCollision) {
    if (Generate3DAssetSourceCollision(*StaticMesh)) {
      StaticMesh->PostEditChange();
    } else {
      UE_LOG(LogTemp, Warning, TEXT("AssetHive: %s 原始网格未生成可用凸包"),
             *StaticMesh->GetName());
    }
    BodySetup = StaticMesh->GetBodySetup();
  }
  if (BodySetup) {
    BodySetup->DefaultInstance.SetCollisionProfileName(
        UCollisionProfile::BlockAll_ProfileName);
    BodySetup->MarkPackageDirty();
  }
  FinalizeImportedAsset(StaticMesh);
}

// 3D Plants 碰撞（md §5.2）：Tree / HeroFoliage 只做树干碰撞——已有碰撞原样保留，
// 缺失时按树干材质槽位（识别不到槽位时退化为高度下段 30%）生成临时凸包；
// Bush / Grass / Micro 不参与碰撞。
static bool IsPlantTrunkSlotToken(const FString &SlotName) {
  const FString Lower = SlotName.ToLower();
  static const TCHAR *const Tokens[] = {TEXT("trunk"), TEXT("bark"),
                                        TEXT("stem"),  TEXT("log"),
                                        TEXT("wood"),  TEXT("branch")};
  for (const TCHAR *Token : Tokens) {
    if (Lower.Contains(Token)) {
      return true;
    }
  }
  return false;
}

static void CollectPlantCollisionPoints(const UStaticMesh &StaticMesh,
                                        const FMeshDescription &MeshDescription,
                                        TSet<FVector> &OutPoints,
                                        bool &bOutUsedTrunkSlots) {
  const FStaticMeshConstAttributes Attributes(MeshDescription);
  const TVertexAttributesConstRef<FVector3f> VertexPositions =
      Attributes.GetVertexPositions();
  const TPolygonGroupAttributesConstRef<FName> PolygonGroupSlotNames =
      Attributes.GetPolygonGroupMaterialSlotNames();
  const TArray<FStaticMaterial> &Slots = StaticMesh.GetStaticMaterials();

  bool bHasTrunkSlot = false;
  for (const FStaticMaterial &Slot : Slots) {
    if (IsPlantTrunkSlotToken(Slot.MaterialSlotName.ToString()) ||
        IsPlantTrunkSlotToken(Slot.ImportedMaterialSlotName.ToString())) {
      bHasTrunkSlot = true;
      break;
    }
  }

  TSet<FIntVector> SeenPoints;
  TArray<FVector> AllPoints;
  TArray<FVertexInstanceID, TInlineAllocator<8>> PolygonVertexInstances;
  bool bGatheredTrunkPoints = false;
  auto AddPoint = [&OutPoints, &SeenPoints](const FVector &Position) {
    const FIntVector Key(FMath::RoundToInt(Position.X * 10.0),
                         FMath::RoundToInt(Position.Y * 10.0),
                         FMath::RoundToInt(Position.Z * 10.0));
    bool bAlreadySeen = false;
    SeenPoints.Add(Key, &bAlreadySeen);
    if (!bAlreadySeen) {
      OutPoints.Add(Position);
    }
  };
  for (const FPolygonID PolygonID : MeshDescription.Polygons().GetElementIDs()) {
    const FPolygonGroupID PolygonGroupID =
        MeshDescription.GetPolygonPolygonGroup(PolygonID);
    FString SlotName = PolygonGroupSlotNames[PolygonGroupID].ToString();
    if (SlotName.IsEmpty() && Slots.IsValidIndex(PolygonGroupID.GetValue())) {
      const FStaticMaterial &Slot = Slots[PolygonGroupID.GetValue()];
      SlotName = Slot.MaterialSlotName.IsNone()
                     ? Slot.ImportedMaterialSlotName.ToString()
                     : Slot.MaterialSlotName.ToString();
    }
    const bool bTrunkPolygon = bHasTrunkSlot && IsPlantTrunkSlotToken(SlotName);
    PolygonVertexInstances.Reset();
    MeshDescription.GetPolygonVertexInstances(PolygonID,
                                              PolygonVertexInstances);
    for (const FVertexInstanceID VertexInstanceID : PolygonVertexInstances) {
      const FVertexID VertexID =
          MeshDescription.GetVertexInstanceVertex(VertexInstanceID);
      const FVector Position(VertexPositions[VertexID]);
      if (bTrunkPolygon && !bGatheredTrunkPoints) {
        bGatheredTrunkPoints = true;
      }
      if (bTrunkPolygon) {
        AddPoint(Position);
      } else if (!bHasTrunkSlot) {
        // 槽位识别失败时才需要收集全网格顶点用于高度下段退化。
        AllPoints.Add(Position);
      }
    }
  }
  if (bGatheredTrunkPoints) {
    bOutUsedTrunkSlots = true;
    return;
  }
  // 没有可识别的树干槽位：退化为“高度下段 30%”，保证仍有临时碰撞。
  OutPoints.Reset();
  SeenPoints.Reset();
  if (AllPoints.Num() == 0) {
    return;
  }
  double MinZ = AllPoints[0].Z;
  double MaxZ = AllPoints[0].Z;
  for (const FVector &Point : AllPoints) {
    MinZ = FMath::Min(MinZ, Point.Z);
    MaxZ = FMath::Max(MaxZ, Point.Z);
  }
  const double SliceHeight = MinZ + (MaxZ - MinZ) * 0.3;
  for (const FVector &Point : AllPoints) {
    if (Point.Z <= SliceHeight) {
      AddPoint(Point);
    }
  }
}

static bool BuildPlantTrunkConvexElement(const UStaticMesh &StaticMesh,
                                         const FMeshDescription &MeshDescription,
                                         FKConvexElem &OutElem,
                                         FString &OutSummary) {
  TSet<FVector> Points;
  bool bUsedTrunkSlots = false;
  CollectPlantCollisionPoints(StaticMesh, MeshDescription, Points,
                              bUsedTrunkSlots);
  if (Points.Num() < 4) {
    return false;
  }
  OutElem.VertexData = Points.Array();
  OutElem.UpdateElemBox();
  OutSummary = FString::Printf(
      TEXT("%s trunk collision from %d vertices (%s)"),
      *StaticMesh.GetName(), OutElem.VertexData.Num(),
      bUsedTrunkSlots ? TEXT("trunk material slots") : TEXT("lower 30% slice"));
  UE_LOG(LogTemp, Display, TEXT("AssetHive import: %s"), *OutSummary);
  return true;
}

static void ConfigurePlantAssetCollision(UStaticMesh *StaticMesh,
                                         const FPlantAssetProfile &Profile) {
  if (!StaticMesh || !Profile.bHandleCollision) {
    return;
  }
  UBodySetup *BodySetup = StaticMesh->GetBodySetup();
  const bool bHasCollision =
      BodySetup && BodySetup->AggGeom.GetElementCount() > 0;
  if (!Profile.bTrunkCollision) {
    // Bush / Grass / Micro：植被不参与碰撞。
    if (bHasCollision) {
      if (UStaticMeshEditorSubsystem *Subsystem =
              GEditor ? GEditor->GetEditorSubsystem<UStaticMeshEditorSubsystem>()
                      : nullptr) {
        Subsystem->RemoveCollisions(StaticMesh);
      } else if (BodySetup) {
        BodySetup->RemoveSimpleCollision();
      }
      BodySetup = StaticMesh->GetBodySetup();
    }
    if (BodySetup) {
      BodySetup->DefaultInstance.SetCollisionProfileName(
          UCollisionProfile::NoCollision_ProfileName);
      BodySetup->MarkPackageDirty();
    }
    FinalizeImportedAsset(StaticMesh);
    return;
  }
  // Tree / HeroFoliage：已有碰撞原样保留，缺失时补一个临时树干凸包。
  if (!bHasCollision) {
    const FMeshDescription *SourceMesh = StaticMesh->GetMeshDescription(0);
    if (BodySetup && SourceMesh) {
      FKConvexElem TrunkElem;
      FString TrunkSummary;
      if (BuildPlantTrunkConvexElement(*StaticMesh, *SourceMesh, TrunkElem,
                                       TrunkSummary)) {
        BodySetup->AggGeom.ConvexElems.Add(MoveTemp(TrunkElem));
        BodySetup->InvalidatePhysicsData();
        BodySetup->CreatePhysicsMeshes();
        BodySetup = StaticMesh->GetBodySetup();
      } else {
        UE_LOG(LogTemp, Warning,
               TEXT("AssetHive import: %s 未找到可用的树干几何，跳过临时碰撞生成"),
               *StaticMesh->GetName());
      }
    }
  }
  if (BodySetup) {
    BodySetup->DefaultInstance.SetCollisionProfileName(
        UCollisionProfile::BlockAll_ProfileName);
    BodySetup->MarkPackageDirty();
  }
  FinalizeImportedAsset(StaticMesh);
}

static FString NormalizePathLower(const FString &Value) {
  FString Result = Value.Replace(TEXT("\\"), TEXT("/"));
  return Result.ToLower();
}

static FString DetectTextureSlot(const FString &SourceFile) {
  const FString Name = FPaths::GetBaseFilename(SourceFile).ToLower();
  // SubsurfaceColor (SSC) slot: the library exports the Translucency (T)
  // texture here, so it must win over the generic "color" rule below.
  if (Name.Contains(TEXT("subsurface")) ||
      Name.Contains(TEXT("translucency")) ||
      Name.Contains(TEXT("translucent")) ||
      Name.Contains(TEXT("transmission")) || Name.Contains(TEXT("sss")))
    return TEXT("subsurfacecolor");
  if (Name.Contains(TEXT("albedo")) || Name.Contains(TEXT("basecolor")) ||
      Name.Contains(TEXT("base_color")) || Name.Contains(TEXT("diffuse")) ||
      Name.Contains(TEXT("color")))
    return TEXT("albedo");
  if (Name.Contains(TEXT("hdr")) || Name.Contains(TEXT("hdri")) ||
      Name.EndsWith(TEXT(".hdr")) || Name.EndsWith(TEXT(".exr")))
    return TEXT("hdr");
  if (Name == TEXT("orm") || Name == TEXT("ormh") ||
      Name.EndsWith(TEXT("_orm")) || Name.EndsWith(TEXT("-orm")) ||
      Name.EndsWith(TEXT("_ormh")) || Name.EndsWith(TEXT("-ormh")) ||
      Name.Contains(TEXT("_orm_")) || Name.Contains(TEXT("-orm-")) ||
      Name.Contains(TEXT("_ormh_")) || Name.Contains(TEXT("-ormh-")))
    return TEXT("orm");
  if (Name.Contains(TEXT("ao")) || Name.Contains(TEXT("ambientocclusion")) ||
      Name.Contains(TEXT("ambient_occlusion")))
    return TEXT("ao");
  if (Name.Contains(TEXT("normal")) || Name.Contains(TEXT("nrm")) ||
      Name.Contains(TEXT("nor")))
    return TEXT("normal");
  if (Name.Contains(TEXT("roughness")) || Name.Contains(TEXT("rough")))
    return TEXT("roughness");
  if (Name.Contains(TEXT("metalness")) || Name.Contains(TEXT("metallic")) ||
      Name.Contains(TEXT("metal")))
    return TEXT("metalness");
  if (Name.Contains(TEXT("emissive")) || Name.Contains(TEXT("emission")) ||
      Name.Contains(TEXT("emit")))
    return TEXT("emissive");
  if (Name.Contains(TEXT("displacement")) || Name.Contains(TEXT("height")))
    return TEXT("displacement");
  if (Name.Contains(TEXT("fuzz")))
    return TEXT("fuzz");
  if (Name.Contains(TEXT("opacitymasked")) ||
      Name.Contains(TEXT("opacity_mask")) ||
      Name.Contains(TEXT("opacitymask")))
    return TEXT("opacity");
  if (Name.Contains(TEXT("mask")) || Name.Contains(TEXT("ordp")))
    return TEXT("mask");
  if (Name.Contains(TEXT("specular")) || Name.Contains(TEXT("spec")))
    return TEXT("specular");
  if (Name.Contains(TEXT("opacity")) || Name.Contains(TEXT("alpha")) ||
      Name.Contains(TEXT("transparency")))
    return TEXT("opacity");
  return TEXT("");
}

static FString DetectModelSuffix(const FString &SourceFile) {
  const FString Name = FPaths::GetBaseFilename(SourceFile).ToLower();
  if (Name.Contains(TEXT("highpoly")) || Name.Contains(TEXT("_high")) ||
      Name.Contains(TEXT("-high")) || Name.EndsWith(TEXT("high")))
    return TEXT("High");
  if (Name.Contains(TEXT("lod0")))
    return TEXT("Lod0");
  if (Name.Contains(TEXT("lod1")))
    return TEXT("Lod1");
  if (Name.Contains(TEXT("lod2")))
    return TEXT("Lod2");
  if (Name.Contains(TEXT("lod3")))
    return TEXT("Lod3");
  if (Name.Contains(TEXT("ztool")) || Name.EndsWith(TEXT(".ztl")))
    return TEXT("Ztool");
  return TEXT("Mesh");
}

static FString ToSlotSuffix(const FString &SlotName) {
  if (SlotName.IsEmpty()) {
    return TEXT("Texture");
  }
  if (SlotName.Equals(TEXT("mask"), ESearchCase::IgnoreCase)) {
    return TEXT("M");
  }
  if (SlotName.Equals(TEXT("hdr"), ESearchCase::IgnoreCase)) {
    return TEXT("HDR");
  }
  if (SlotName.Equals(TEXT("displacement"), ESearchCase::IgnoreCase) ||
      SlotName.Equals(TEXT("height"), ESearchCase::IgnoreCase)) {
    // Surface / Decal 的高度贴图统一 _Dis 后缀（2026-10-27）。
    return TEXT("Dis");
  }
  if (SlotName.Equals(TEXT("subsurfacecolor"), ESearchCase::IgnoreCase)) {
    return TEXT("SSC");
  }
  FString Result = SlotName.ToLower();
  Result[0] = FChar::ToUpper(Result[0]);
  return Result;
}

static void AppendImportedObjects(UAssetImportTask *Task,
                                  TArray<UObject *> &OutObjects) {
  if (!Task) {
    return;
  }
  OutObjects.Append(Task->GetObjects());
  for (const FString &ImportedPath : Task->ImportedObjectPaths) {
    if (UObject *ImportedObject =
            StaticLoadObject(UObject::StaticClass(), nullptr, *ImportedPath)) {
      OutObjects.AddUnique(ImportedObject);
    }
  }
}

static UFbxImportUI *MakeStaticMeshImportOptions(bool bBuildNanite = true) {
  UFbxImportUI *ImportOptions = NewObject<UFbxImportUI>();
  ImportOptions->bImportMesh = true;
  ImportOptions->bImportMaterials = false;
  ImportOptions->bImportTextures = false;
  ImportOptions->bImportAnimations = false;
  ImportOptions->bImportAsSkeletal = false;
  ImportOptions->bAutomatedImportShouldDetectType = false;
  ImportOptions->MeshTypeToImport = FBXIT_StaticMesh;
  if (ImportOptions->StaticMeshImportData) {
    ImportOptions->StaticMeshImportData->bGenerateLightmapUVs = false;
    ImportOptions->StaticMeshImportData->bAutoGenerateCollision = false;
    // Honor the FBX file unit (cm/m). Legacy foliage OPAQUE FBXs were
    // exported as meters (UnitScaleFactor=100) with a 0.01 root scale; the
    // cm conversion cancels that scale. cm-native FBX files are unchanged.
    ImportOptions->StaticMeshImportData->bConvertSceneUnit = true;
    // These meshes are always finalized as Nanite. Set it before the initial
    // FBX build instead of first constructing a full conventional render mesh.
    // Temporary LOD sources skip the build because only their mesh description
    // is copied into the destination mesh.
    ImportOptions->StaticMeshImportData->bBuildNanite = bBuildNanite;
    // Preserve authored normals; UE still generates missing normals/tangents.
    ImportOptions->StaticMeshImportData->NormalImportMethod = FBXNIM_ImportNormals;
  }
  return ImportOptions;
}

static UStaticMesh *ImportStaticMeshAsset(FAssetToolsModule &AssetToolsModule,
                                          const FString &SourceFile,
                                          const FString &DestinationPath,
                                          const FString &DestinationName,
                                          bool bBuildNanite = true,
                                          TArray<UStaticMesh*>* AllMeshes = nullptr) {
  UAssetImportTask *Task = NewObject<UAssetImportTask>();
  Task->Filename = SourceFile;
  Task->DestinationPath = DestinationPath;
  Task->DestinationName = DestinationName;
  Task->bReplaceExisting = true;
  Task->bAutomated = true;
  Task->bAsync = false;
  Task->bSave = false;
  Task->Options = MakeStaticMeshImportOptions(bBuildNanite);
  AssetToolsModule.Get().ImportAssetTasks({Task});

  TArray<UObject *> ImportedObjects;
  AppendImportedObjects(Task, ImportedObjects);
  UStaticMesh* First = nullptr;
  for (UObject *ImportedObject : ImportedObjects) {
    if (UStaticMesh *StaticMesh = Cast<UStaticMesh>(ImportedObject)) {
      if (!First) First = StaticMesh;
      if (AllMeshes) AllMeshes->AddUnique(StaticMesh);
    }
  }
  return First;
}

static FString NormalizeModelVariantKey(const FString &RawValue) {
  FString Value = RawValue;
  Value.TrimStartAndEndInline();
  if (Value.IsEmpty()) {
    return TEXT("01");
  }

  const FRegexPattern PrefixPattern(
      TEXT("(?i)^(?:variation|variant|var)[\\s._-]*(.+)$"));
  FRegexMatcher PrefixMatcher(PrefixPattern, Value);
  if (PrefixMatcher.FindNext()) {
    Value = PrefixMatcher.GetCaptureGroup(1);
  }

  FString CleanValue;
  CleanValue.Reserve(Value.Len());
  for (const TCHAR Character : Value) {
    if (FChar::IsAlnum(Character) || Character == TEXT('_') ||
        Character == TEXT('-')) {
      CleanValue.AppendChar(Character);
    }
  }
  CleanValue.TrimStartAndEndInline();
  CleanValue.ReplaceInline(TEXT("_"), TEXT(""));
  CleanValue.ReplaceInline(TEXT("-"), TEXT(""));
  if (CleanValue.IsEmpty()) {
    return TEXT("01");
  }

  const FString NumericPart = CleanValue.EndsWith(TEXT("OPAQUE"), ESearchCase::IgnoreCase)
      ? CleanValue.LeftChop(6) : CleanValue;
  if (NumericPart.IsNumeric()) {
    const int32 NumericValue = FCString::Atoi(*NumericPart);
    if (NumericValue > 0) {
      return FString::Printf(TEXT("%02d%s"), NumericValue, NumericPart.Len() == CleanValue.Len() ? TEXT("") : TEXT("OPAQUE"));
    }
    return TEXT("01");
  }

  CleanValue.ToUpperInline();
  return CleanValue.Left(32);
}

// The library marks transparency-cut foliage variants with an OPAQUE suffix.
// The canonical file form is 01_OPAQUE; the legacy compact form 01OPAQUE and
// metadata keys such as 01OPAQUE remain supported. Cut meshes keep the asset
// texture set but must render as true Opaque surfaces instead of Masked.
static bool IsOpaqueModelVariantKey(const FString &VariantKey) {
  FString Value = VariantKey.TrimStartAndEnd().ToUpper();
  Value.ReplaceInline(TEXT("_"), TEXT(""));
  Value.ReplaceInline(TEXT("-"), TEXT(""));
  return Value.EndsWith(TEXT("OPAQUE"));
}

// A masked/LOD fallback variant still needs the original Masked/Atlas
// material set. When every imported model variant is a cut OPAQUE variant,
// that set is redundant and must not be created.
static bool HasMaskedPlantModelVariant(
    const TMap<UStaticMesh *, FString> &VariantKeyByMesh,
    const TSet<FString> &OpaqueModelVariantKeys) {
  for (const TPair<UStaticMesh *, FString> &VariantPair : VariantKeyByMesh) {
    const bool bOpaqueVariant =
        IsOpaqueModelVariantKey(VariantPair.Value) ||
        OpaqueModelVariantKeys.Contains(
            NormalizeModelVariantKey(VariantPair.Value));
    if (!bOpaqueVariant) {
      return true;
    }
  }
  return false;
}

static bool IsAcceptedModelVariantToken(const FString &Token) {
  const FString LowerToken = Token.ToLower();
  if (LowerToken.IsEmpty() || LowerToken == TEXT("base") ||
      LowerToken == TEXT("default") || LowerToken == TEXT("high") ||
      LowerToken == TEXT("highpoly") || LowerToken == TEXT("low") ||
      LowerToken == TEXT("mid") || LowerToken == TEXT("preview") ||
      LowerToken == TEXT("render") || LowerToken == TEXT("thumb") ||
      LowerToken == TEXT("thumbnail")) {
    return false;
  }
  if (LowerToken.StartsWith(TEXT("lod"))) {
    return false;
  }
  if (LowerToken == TEXT("1k") || LowerToken == TEXT("2k") ||
      LowerToken == TEXT("4k") || LowerToken == TEXT("8k") ||
      LowerToken == TEXT("16k") || LowerToken == TEXT("32k")) {
    return false;
  }
  if (Token.Len() > 6) {
    return false;
  }
  for (const TCHAR Character : Token) {
    if (!FChar::IsAlnum(Character)) {
      return false;
    }
  }
  return true;
}

static bool IsBarePlantVariantToken(const FString &Token) {
  if (!IsAcceptedModelVariantToken(Token)) {
    return false;
  }
  if (Token.IsNumeric()) {
    return true;
  }
  if (Token.Len() == 1 && FChar::IsAlpha(Token[0])) {
    return true;
  }
  const FRegexPattern BarePattern(
      TEXT("^(?:[A-Za-z]\\d{1,2}|\\d{1,3}[A-Za-z])$"));
  FRegexMatcher BareMatcher(BarePattern, Token);
  return BareMatcher.FindNext();
}

static bool ExtractPlantVariantAndLod(const FString &SourceFile,
                                      FString &OutVariantKey,
                                      int32 &OutLodIndex) {
  const FString Base = FPaths::GetBaseFilename(SourceFile).ToLower();
  const FString FullPath = SourceFile.Replace(TEXT("\\"), TEXT("/")).ToLower();
  OutVariantKey = TEXT("01");
  OutLodIndex = 0;

  {
    const FRegexPattern LodPattern(TEXT("lod(\\d+)"));
    FRegexMatcher LodMatcher(LodPattern, Base);
    if (LodMatcher.FindNext()) {
      const FString Token = LodMatcher.GetCaptureGroup(1);
      OutLodIndex = FMath::Max(0, FCString::Atoi(*Token));
    }
  }

  {
    const FRegexPattern VariantNamedPattern(
        TEXT("(?:^|[/_\\-.])(?:variation|variant|var)_?([A-Za-z0-9]{1,6})(?=$|[/_\\-.])"));
    FRegexMatcher VariantNamedMatcher(VariantNamedPattern, FullPath);
    FString Token;
    while (VariantNamedMatcher.FindNext()) {
      Token = VariantNamedMatcher.GetCaptureGroup(1);
    }
    if (!Token.IsEmpty() && IsAcceptedModelVariantToken(Token)) {
      OutVariantKey = NormalizeModelVariantKey(Token);
      return true;
    }
  }

  {
    const FRegexPattern VariantPattern(
        TEXT("(^|[_\\-.])([A-Za-z0-9]{1,6})(?:$|[_\\-.])"));
    FRegexMatcher VariantMatcher(VariantPattern, Base);
    FString Token;
    while (VariantMatcher.FindNext()) {
      const FString Candidate = VariantMatcher.GetCaptureGroup(2);
      if (IsBarePlantVariantToken(Candidate)) {
        Token = Candidate;
      }
    }
    if (!Token.IsEmpty()) {
      OutVariantKey = NormalizeModelVariantKey(Token);
    }
  }

  return true;
}

static FString NormalizeModelSourceKey(const FString &SourceFile) {
  return FPaths::ConvertRelativePathToFull(SourceFile)
      .Replace(TEXT("\\"), TEXT("/"))
      .ToLower();
}

// 整批模型变体是否都是内部 _OPAQUE 裁切：决定使用 Op 目录标识，网格保留原变体名。
// 判据与导入循环内保持一致：modelVariants 的 opaque 标志 / 变体键后缀优先，其次看文件名后缀；
// 只要有一项不是裁切变体（混合批次），就返回 false，不把整个资产目录标为 Op。
static bool IsOpaquePlantModelSet(const TSharedPtr<FJsonObject> &AssetObject);

static bool ReadModelVariantKey(const TSharedPtr<FJsonObject> &Object,
                                FString &OutVariantKey) {
  if (!Object.IsValid()) {
    return false;
  }

  const TCHAR *StringFields[] = {TEXT("variantKey"), TEXT("variation"),
                                 TEXT("variant"), TEXT("variantName"),
                                 TEXT("variationName"), TEXT("variantNumber")};
  for (const TCHAR *FieldName : StringFields) {
    FString TextValue;
    if (Object->TryGetStringField(FieldName, TextValue) &&
        !TextValue.TrimStartAndEnd().IsEmpty()) {
      OutVariantKey = NormalizeModelVariantKey(TextValue);
      return true;
    }
  }

  double NumericValue = 0.0;
  if (Object->TryGetNumberField(TEXT("variantNumber"), NumericValue) &&
      NumericValue > 0.0) {
    OutVariantKey = NormalizeModelVariantKey(
        FString::FromInt(FMath::Max(1, FMath::RoundToInt(NumericValue))));
    return true;
  }

  return false;
}

static bool IsOpaquePlantModelSet(const TSharedPtr<FJsonObject> &AssetObject) {
  if (!AssetObject.IsValid()) {
    return false;
  }
  int32 TotalCount = 0;
  int32 OpaqueCount = 0;
  const TArray<TSharedPtr<FJsonValue>> *ModelVariants = nullptr;
  if (AssetObject->TryGetArrayField(TEXT("modelVariants"), ModelVariants) &&
      ModelVariants != nullptr) {
    for (const TSharedPtr<FJsonValue> &VariantValue : *ModelVariants) {
      if (!VariantValue.IsValid() || VariantValue->Type != EJson::Object) {
        continue;
      }
      const TSharedPtr<FJsonObject> VariantObject = VariantValue->AsObject();
      if (!VariantObject.IsValid()) {
        continue;
      }
      FString VariantKey;
      if (!ReadModelVariantKey(VariantObject, VariantKey)) {
        continue;
      }
      bool bOpaqueVariant = false;
      VariantObject->TryGetBoolField(TEXT("opaque"), bOpaqueVariant);
      TotalCount += 1;
      if (bOpaqueVariant || IsOpaqueModelVariantKey(VariantKey)) {
        OpaqueCount += 1;
      }
    }
  }
  if (TotalCount == 0) {
    // 老载荷没有 modelVariants：退回按文件名判断（与导入循环里的文件名判定同口径）。
    const TArray<TSharedPtr<FJsonValue>> *ModelFiles = nullptr;
    if (!AssetObject->TryGetArrayField(TEXT("modelFiles"), ModelFiles) ||
        ModelFiles == nullptr) {
      return false;
    }
    for (const TSharedPtr<FJsonValue> &FileValue : *ModelFiles) {
      if (!FileValue.IsValid() || FileValue->Type != EJson::String) {
        continue;
      }
      const FString SourceFile = FileValue->AsString();
      if (FPaths::GetExtension(SourceFile).ToLower() == TEXT("abc")) {
        continue;
      }
      TotalCount += 1;
      if (IsOpaqueModelVariantKey(FPaths::GetBaseFilename(SourceFile))) {
        OpaqueCount += 1;
      }
    }
  }
  return TotalCount > 0 && OpaqueCount == TotalCount;
}

static FString ResolveModelVariantKey(
    const FString &SourceFile,
    const TMap<FString, FString> &ExplicitVariantByFile,
    int32 FallbackVariantNumber) {
  const FString SourceKey = NormalizeModelSourceKey(SourceFile);
  if (const FString *ExplicitVariant = ExplicitVariantByFile.Find(SourceKey)) {
    if (!ExplicitVariant->IsEmpty()) {
      return NormalizeModelVariantKey(*ExplicitVariant);
    }
  }

  FString ParsedVariant = TEXT("01");
  int32 LodIndex = 0;
  ExtractPlantVariantAndLod(SourceFile, ParsedVariant, LodIndex);
  if (!ParsedVariant.IsEmpty()) {
    return ParsedVariant;
  }
  return NormalizeModelVariantKey(FString::FromInt(FMath::Max(1, FallbackVariantNumber)));
}

// 旧客户端可能同时发送映射盘路径和 UNC 路径。只对同名同变体的候选查询文件标识，
// 避免为一般的批量导入逐个增加网络请求。无法确认时保留原文件。
static bool IsSameAssetHiveModelFile(const FString &Left, const FString &Right) {
  if (Left.Equals(Right, ESearchCase::CaseSensitive)) {
    return true;
  }
#if PLATFORM_WINDOWS
  std::error_code Error;
  return std::filesystem::equivalent(std::filesystem::path(*Left),
                                     std::filesystem::path(*Right), Error) && !Error;
#else
  return false;
#endif
}

static TArray<FString> CollectUniqueModelFiles(
    const TArray<TSharedPtr<FJsonValue>> &Files,
    const TMap<FString, FString> &ExplicitVariantByFile) {
  TArray<FString> Result;
  TMap<FString, TArray<FString>> Candidates;
  for (const TSharedPtr<FJsonValue> &Value : Files) {
    if (!Value.IsValid() || Value->Type != EJson::String) {
      continue;
    }
    const FString Source = Value->AsString();
    if (!FPaths::FileExists(Source)) {
      UE_LOG(LogTemp, Warning, TEXT("Source file missing: %s"), *Source);
      continue;
    }
    if (FPaths::GetExtension(Source).Equals(TEXT("abc"), ESearchCase::IgnoreCase)) {
      continue;
    }
    const FString Variant = ResolveModelVariantKey(Source, ExplicitVariantByFile, 1);
    const FString Key = Variant + TEXT("/") + FPaths::GetCleanFilename(NormalizeModelSourceKey(Source));
    TArray<FString> &Seen = Candidates.FindOrAdd(Key);
    if (Seen.ContainsByPredicate([&Source](const FString &Other) {
          return IsSameAssetHiveModelFile(Other, Source);
        })) {
      UE_LOG(LogTemp, Display, TEXT("AssetHive: skipped duplicate model path %s"), *Source);
      continue;
    }
    Seen.Add(Source);
    Result.Add(Source);
  }
  return Result;
}

// Grass/Bush 有两种导出方式（软件侧导出面板选择）：OPAQUE 版本 = 裁切模型 +
// Opaque 材质、不带 LOD；LOD 版本 = 原始 Masked 模型 + 该变体自己的 LOD 链。
// 这里读取 LOD 版本的目标 LOD 列表（lod 已是目标序号 1..N）。
struct FPlantModelLodEntry {
  FString SourceFile;
  FString VariantKey = TEXT("01");
  int32 LodIndex = 0;
  bool bBillboard = false;
  int32 MaterialGroupId = INDEX_NONE;
};

static void CollectPlantModelLodPlan(
    const TSharedPtr<FJsonObject> &AssetObject,
    TMap<FString, TArray<FPlantModelLodEntry>> &OutLodsByVariant) {
  OutLodsByVariant.Reset();
  if (!AssetObject.IsValid()) {
    return;
  }
  const TArray<TSharedPtr<FJsonValue>> *ModelLods = nullptr;
  if (!AssetObject->TryGetArrayField(TEXT("modelLods"), ModelLods) ||
      ModelLods == nullptr) {
    return;
  }
  for (const TSharedPtr<FJsonValue> &LodValue : *ModelLods) {
    if (!LodValue.IsValid() || LodValue->Type != EJson::Object) {
      continue;
    }
    const TSharedPtr<FJsonObject> LodObject = LodValue->AsObject();
    if (!LodObject.IsValid()) {
      continue;
    }
    FString SourceFile;
    if (!LodObject->TryGetStringField(TEXT("file"), SourceFile) &&
        !LodObject->TryGetStringField(TEXT("path"), SourceFile) &&
        !LodObject->TryGetStringField(TEXT("uri"), SourceFile)) {
      continue;
    }
    if (SourceFile.IsEmpty() || !FPaths::FileExists(SourceFile)) {
      UE_LOG(LogTemp, Warning, TEXT("Source file missing: %s"), *SourceFile);
      continue;
    }
    int32 LodIndex = 0;
    double RawLodIndex = 0.0;
    if (LodObject->TryGetNumberField(TEXT("lod"), RawLodIndex)) {
      LodIndex = FMath::Max(0, FMath::RoundToInt(RawLodIndex));
    }
    FString VariantKey;
    if (!ReadModelVariantKey(LodObject, VariantKey)) {
      const TMap<FString, FString> EmptyVariantMap;
      VariantKey = ResolveModelVariantKey(SourceFile, EmptyVariantMap, 1);
    }
    FPlantModelLodEntry Entry;
    Entry.SourceFile = SourceFile;
    Entry.VariantKey = NormalizeModelVariantKey(VariantKey);
    Entry.LodIndex = LodIndex;
    FString MaterialRole;
    LodObject->TryGetStringField(TEXT("materialRole"), MaterialRole);
    Entry.bBillboard = MaterialRole.Equals(TEXT("billboard"), ESearchCase::IgnoreCase);
    double GroupId = INDEX_NONE;
    if (LodObject->TryGetNumberField(TEXT("materialGroupId"), GroupId)) Entry.MaterialGroupId = FMath::RoundToInt(GroupId);
    OutLodsByVariant.FindOrAdd(Entry.VariantKey).Add(Entry);
  }
  for (TPair<FString, TArray<FPlantModelLodEntry>> &Pair : OutLodsByVariant) {
    Pair.Value.Sort([](const FPlantModelLodEntry &A,
                       const FPlantModelLodEntry &B) {
      if (A.LodIndex != B.LodIndex) {
        return A.LodIndex < B.LodIndex;
      }
      return A.SourceFile < B.SourceFile;
    });
  }
}

// Merge the exported LOD chain into the imported base mesh (Masked 植被的 LOD
// 版本). The custom LOD mesh descriptions live inside the destination package
// afterwards, so the meshes imported only as LOD sources are deleted again.
static int32 ImportPlantCustomLods(FAssetToolsModule &AssetToolsModule,
                                   UStaticMesh *BaseMesh,
                                   const TArray<FPlantModelLodEntry> &Lods,
                                   const FString &AssetFolder,
                                   const FString &BaseMeshName) {
  if (!BaseMesh) {
    return 0;
  }
  int32 MergedLodCount = 0;
  for (const FPlantModelLodEntry &Lod : Lods) {
    // LOD0 is the base mesh that was imported already.
    if (Lod.LodIndex <= 0 || Lod.SourceFile.IsEmpty()) {
      continue;
    }
    const FString TempMeshName =
        FString::Printf(TEXT("TEMP_%s_LOD%d"), *BaseMeshName, Lod.LodIndex);
    UStaticMesh *LodMesh =
        ImportStaticMeshAsset(AssetToolsModule, Lod.SourceFile, AssetFolder,
                              TempMeshName, /*bBuildNanite=*/false);
    if (!LodMesh) {
      UE_LOG(LogTemp, Warning,
             TEXT("AssetHive import: failed to import LOD source %s"),
             *Lod.SourceFile);
      continue;
    }
    if (BaseMesh->SetCustomLOD(LodMesh, Lod.LodIndex, Lod.SourceFile)) {
      MergedLodCount += 1;
    } else {
      UE_LOG(LogTemp, Warning,
             TEXT("AssetHive import: failed to set LOD %d from %s"),
             Lod.LodIndex, *Lod.SourceFile);
    }
    ObjectTools::DeleteSingleObject(LodMesh,
                                    /*bPerformReferenceCheck=*/false);
  }
  return MergedLodCount;
}

// LOD0 可能仅有 Atlas 槽；独立 Billboard 槽需同时记录在源网格和 section 映射，保证重建后仍保留。
static bool AssignPlantBillboardLodMaterial(UStaticMesh *Mesh, int32 Lod,
                                           UMaterialInstanceConstant *Material) {
  if (!Mesh || !Material || Lod <= 0 || !Mesh->IsSourceModelValid(Lod)) return false;
  FMeshDescription *Description = Mesh->GetMeshDescription(Lod);
  if (!Description || Description->PolygonGroups().Num() == 0) return false;
  auto &Slots = Mesh->GetStaticMaterials();
  int32 SlotIndex = Slots.IndexOfByPredicate([&](const FStaticMaterial &Slot) {
    return Slot.MaterialInterface == Material;
  });
  if (SlotIndex == INDEX_NONE) SlotIndex = Slots.Add(FStaticMaterial(Material, Material->GetFName(), Material->GetFName()));
  const FName SlotName = Slots[SlotIndex].ImportedMaterialSlotName;
  auto Names = FStaticMeshAttributes(*Description).GetPolygonGroupMaterialSlotNames();
  for (const FPolygonGroupID Group : Description->PolygonGroups().GetElementIDs()) Names[Group] = SlotName;
  const int32 Sections = FMath::Max(Mesh->GetSectionInfoMap().GetSectionNumber(Lod), Description->PolygonGroups().Num());
  for (int32 Section = 0; Section < Sections; ++Section) {
    FMeshSectionInfo Info = Mesh->GetSectionInfoMap().Get(Lod, Section);
    Info.MaterialIndex = SlotIndex;
    Mesh->GetSectionInfoMap().Set(Lod, Section, Info);
    Mesh->GetOriginalSectionInfoMap().Set(Lod, Section, Info);
  }
  Mesh->CommitMeshDescription(Lod);
  return true;
}

static UFoliageType_InstancedStaticMesh *
CreateFoliageTypeAsset(const FString &AssetFolder, const FString &AssetName,
                       UStaticMesh *StaticMesh, FAssetHiveDependencyPolicy* Policy = nullptr) {
  if (!StaticMesh) {
    return nullptr;
  }
  // FoliageType 跟随静态网格体名称，将 SM_ 前缀换成 FT_。
  FString FoliageStem = StaticMesh->GetName();
  if (FoliageStem.StartsWith(TEXT("SM_"), ESearchCase::CaseSensitive)) {
    FoliageStem.RightChopInline(3);
  } else if (FoliageStem.IsEmpty()) {
    FoliageStem = AssetName;
  }
  const FString FoliageAssetName =
      FString::Printf(TEXT("FT_%s"), *FoliageStem);
  UFoliageType_InstancedStaticMesh* Existing = nullptr;
  if (Policy && Policy->Reuse(AssetFolder, FoliageAssetName, Existing)) return Existing;
  const FString PackagePath = AssetFolder / FoliageAssetName;
  UPackage *Package = CreatePackage(*PackagePath);
  if (!Package) {
    return nullptr;
  }
  UFoliageType_InstancedStaticMesh *FoliageType =
      FindObject<UFoliageType_InstancedStaticMesh>(Package, *FoliageAssetName);
  const bool bIsNew = FoliageType == nullptr;
  if (!FoliageType) {
    FoliageType = NewObject<UFoliageType_InstancedStaticMesh>(
        Package, *FoliageAssetName, RF_Public | RF_Standalone);
  }
  if (!FoliageType) {
    return nullptr;
  }
  FoliageType->SetStaticMesh(StaticMesh);
  FoliageType->PostEditChange();
  // Display 在项目日志里会被过滤，用 Warning 保证导入后能看到 FT 的落点（每个网格一行）。
  UE_LOG(LogTemp, Warning, TEXT("AssetHive import: FoliageType %s <- %s"),
         *FoliageType->GetPathName(), *StaticMesh->GetName());
  FoliageType->MarkPackageDirty();
  FinalizeImportedAsset(FoliageType);
  if (bIsNew) {
    FAssetRegistryModule::AssetCreated(FoliageType);
  }
  return FoliageType;
}

struct FTexturePixels {
  int32 Width = 0;
  int32 Height = 0;
  TArray<FColor> Pixels;
};

static bool ReadTexturePixels(UTexture2D *Texture, FTexturePixels &OutPixels) {
  if (!Texture) {
    return false;
  }
  constexpr int64 MaxTextureDimension = 16384;
  constexpr int64 MaxPixelCount = MaxTextureDimension * MaxTextureDimension;

  if (Texture->Source.IsValid()) {
    const int32 Width = Texture->Source.GetSizeX();
    const int32 Height = Texture->Source.GetSizeY();
    const int64 PixelCount64 =
        static_cast<int64>(Width) * static_cast<int64>(Height);
    if (Width <= 0 || Height <= 0 || Width > MaxTextureDimension ||
        Height > MaxTextureDimension || PixelCount64 <= 0 ||
        PixelCount64 > MaxPixelCount || PixelCount64 > MAX_int32) {
      return false;
    }
    const int32 PixelCount = static_cast<int32>(PixelCount64);

    TArray64<uint8> RawData;
    if (!Texture->Source.GetMipData(RawData, 0)) {
      return false;
    }

    const ETextureSourceFormat Format = Texture->Source.GetFormat();
    OutPixels.Width = Width;
    OutPixels.Height = Height;
    OutPixels.Pixels.SetNum(PixelCount);

    if (Format == TSF_BGRA8) {
      const int64 RequiredBytes =
          PixelCount64 * static_cast<int64>(sizeof(FColor));
      if (RequiredBytes <= 0 || RawData.Num() < RequiredBytes) {
        return false;
      }
      FMemory::Memcpy(OutPixels.Pixels.GetData(), RawData.GetData(),
                      PixelCount * sizeof(FColor));
      return true;
    }
    if (Format == TSF_G8) {
      if (RawData.Num() < PixelCount) {
        return false;
      }
      for (int32 Index = 0; Index < PixelCount; Index++) {
        const uint8 Value = RawData[Index];
        OutPixels.Pixels[Index] = FColor(Value, Value, Value, 255);
      }
      return true;
    }
  }
  const FTexturePlatformData *PlatformData = Texture->GetPlatformData();
  if (!PlatformData || PlatformData->Mips.Num() <= 0) {
    return false;
  }
  const FTexture2DMipMap &Mip = PlatformData->Mips[0];
  const int32 Width = Mip.SizeX;
  const int32 Height = Mip.SizeY;
  const int64 PixelCount64 =
      static_cast<int64>(Width) * static_cast<int64>(Height);
  if (Width <= 0 || Height <= 0 || Width > MaxTextureDimension ||
      Height > MaxTextureDimension || PixelCount64 <= 0 ||
      PixelCount64 > MaxPixelCount || PixelCount64 > MAX_int32) {
    return false;
  }
  const int32 PixelCount = static_cast<int32>(PixelCount64);
  const int64 RequiredRGBA = PixelCount64 * 4;
  OutPixels.Width = Width;
  OutPixels.Height = Height;
  OutPixels.Pixels.SetNum(PixelCount);

  const EPixelFormat PixelFormat = PlatformData->PixelFormat;
  const void *RawPtr = Mip.BulkData.LockReadOnly();
  if (!RawPtr) {
    Mip.BulkData.Unlock();
    return false;
  }
  const int64 RawSize = Mip.BulkData.GetBulkDataSize();
  bool bOk = false;
  if ((PixelFormat == PF_B8G8R8A8 || PixelFormat == PF_R8G8B8A8) &&
      RawSize >= RequiredRGBA) {
    const uint8 *Bytes = static_cast<const uint8 *>(RawPtr);
    for (int32 Index = 0; Index < PixelCount; Index++) {
      const int32 Offset = Index * 4;
      if (PixelFormat == PF_B8G8R8A8) {
        OutPixels.Pixels[Index] = FColor(Bytes[Offset + 2], Bytes[Offset + 1],
                                         Bytes[Offset], Bytes[Offset + 3]);
      } else {
        OutPixels.Pixels[Index] = FColor(Bytes[Offset], Bytes[Offset + 1],
                                         Bytes[Offset + 2], Bytes[Offset + 3]);
      }
    }
    bOk = true;
  } else if ((PixelFormat == PF_G8 || PixelFormat == PF_R8) &&
             RawSize >= PixelCount) {
    const uint8 *Bytes = static_cast<const uint8 *>(RawPtr);
    for (int32 Index = 0; Index < PixelCount; Index++) {
      const uint8 Value = Bytes[Index];
      OutPixels.Pixels[Index] = FColor(Value, Value, Value, 255);
    }
    bOk = true;
  }
  Mip.BulkData.Unlock();
  return bOk;
}

static uint8 SampleChannel(const FTexturePixels *Pixels, float U, float V,
                           int32 ChannelIndex, uint8 DefaultValue) {
  if (!Pixels || Pixels->Width <= 0 || Pixels->Height <= 0 ||
      Pixels->Pixels.IsEmpty()) {
    return DefaultValue;
  }
  const int32 X = FMath::Clamp(FMath::FloorToInt(U * (Pixels->Width - 1)), 0,
                               Pixels->Width - 1);
  const int32 Y = FMath::Clamp(FMath::FloorToInt(V * (Pixels->Height - 1)), 0,
                               Pixels->Height - 1);
  const FColor &Pixel = Pixels->Pixels[Y * Pixels->Width + X];
  if (ChannelIndex == 0)
    return Pixel.R;
  if (ChannelIndex == 1)
    return Pixel.G;
  if (ChannelIndex == 2)
    return Pixel.B;
  return Pixel.A;
}

static uint8 SampleLuminance(const FTexturePixels *Pixels, float U, float V,
                             uint8 DefaultValue) {
  if (!Pixels || Pixels->Width <= 0 || Pixels->Height <= 0 ||
      Pixels->Pixels.IsEmpty()) {
    return DefaultValue;
  }
  const int32 X = FMath::Clamp(FMath::FloorToInt(U * (Pixels->Width - 1)), 0,
                               Pixels->Width - 1);
  const int32 Y = FMath::Clamp(FMath::FloorToInt(V * (Pixels->Height - 1)), 0,
                               Pixels->Height - 1);
  const FColor &Pixel = Pixels->Pixels[Y * Pixels->Width + X];
  const float Luma =
      (0.2126f * Pixel.R) + (0.7152f * Pixel.G) + (0.0722f * Pixel.B);
  return static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(Luma), 0, 255));
}

// 返回的贴图处于编辑状态，调用方设置完预设后必须调用 PostEditChange。
// 重导入复用已加载对象；在写 Source 前停止旧构建，一次提交完整、独立的像素负载。
static UTexture2D *BeginAssetHiveTextureSourceUpdate(
    const FString &AssetFolder, const FString &AssetName, int32 Width,
    int32 Height, const TArray<FColor> &Pixels, bool &bOutIsNew) {
  bOutIsNew = false;
  if (Width <= 0 || Height <= 0 ||
      static_cast<int64>(Width) * Height != Pixels.Num()) {
    GAssetHiveImportFailed = true;
    UE_LOG(LogTemp, Error, TEXT("AssetHive: 生成纹理 %s 的像素尺寸无效"), *AssetName);
    return nullptr;
  }
  const FString PackagePath = AssetFolder / AssetName;
  UPackage *Package = CreatePackage(*PackagePath);
  if (!Package) return nullptr;
  if (FPackageName::DoesPackageExist(PackagePath)) {
    Package->FullyLoad();
  }
  UObject *Existing = FindObject<UObject>(Package, *AssetName);
  UTexture2D *Texture = Cast<UTexture2D>(Existing);
  if (Existing && !Texture) {
    GAssetHiveImportFailed = true;
    UE_LOG(LogTemp, Error, TEXT("AssetHive: %s 已存在且不是 Texture2D，未覆盖"), *PackagePath);
    return nullptr;
  }
  bOutIsNew = Texture == nullptr;
  if (!Texture) {
    Texture = NewObject<UTexture2D>(Package, *AssetName, RF_Public | RF_Standalone);
  }
  if (!Texture) return nullptr;
  Texture->PreEditChange(nullptr);
  Texture->Source.Init(Width, Height, 1, 1, TSF_BGRA8,
                       reinterpret_cast<const uint8 *>(Pixels.GetData()));
  return Texture;
}

static void FinishAssetHiveTextureSourceUpdate(UTexture2D *Texture, bool bIsNew) {
  Texture->PostEditChange();
  ForceTextureDataReady(Texture);
  FinalizeImportedAsset(Texture);
  if (bIsNew) FAssetRegistryModule::AssetCreated(Texture);
}

static UTexture2D *CreatePackedMaskTexture(
    const FString &AssetFolder, const FString &TextureAssetName,
    UTexture2D *AOTexture, int32 AOChannel, UTexture2D *RoughnessTexture,
    int32 RoughnessChannel, UTexture2D *DisplacementTexture,
    int32 DisplacementChannel, UTexture2D *OpacityTexture, int32 OpacityChannel,
    UTexture2D *SizeRefA, UTexture2D *SizeRefB) {
  const bool HasAOInput = AOTexture != nullptr;
  const bool HasRoughnessInput = RoughnessTexture != nullptr;
  const bool HasDisplacementInput = DisplacementTexture != nullptr;
  FTexturePixels AOPixels;
  FTexturePixels RoughnessPixels;
  FTexturePixels DisplacementPixels;
  FTexturePixels OpacityPixels;
  const bool HasAO = ReadTexturePixels(AOTexture, AOPixels);
  const bool HasRoughness =
      ReadTexturePixels(RoughnessTexture, RoughnessPixels);
  const bool HasDisplacement =
      ReadTexturePixels(DisplacementTexture, DisplacementPixels);
  const bool HasOpacity = ReadTexturePixels(OpacityTexture, OpacityPixels);
  int32 Width = 0;
  int32 Height = 0;
  if (HasAO) {
    Width = AOPixels.Width;
    Height = AOPixels.Height;
  } else if (HasRoughness) {
    Width = RoughnessPixels.Width;
    Height = RoughnessPixels.Height;
  } else if (HasDisplacement) {
    Width = DisplacementPixels.Width;
    Height = DisplacementPixels.Height;
  } else if (HasOpacity) {
    Width = OpacityPixels.Width;
    Height = OpacityPixels.Height;
  } else {
    FTexturePixels RefPixels;
    if (ReadTexturePixels(SizeRefA, RefPixels) ||
        ReadTexturePixels(SizeRefB, RefPixels)) {
      Width = RefPixels.Width;
      Height = RefPixels.Height;
    } else {
      Width = 1024;
      Height = 1024;
    }
  }

  TArray<FColor> PackedPixels;
  PackedPixels.SetNumUninitialized(Width * Height);
  for (int32 Y = 0; Y < Height; Y++) {
    for (int32 X = 0; X < Width; X++) {
      const float U =
          Width > 1 ? static_cast<float>(X) / static_cast<float>(Width - 1)
                    : 0.0f;
      const float V =
          Height > 1 ? static_cast<float>(Y) / static_cast<float>(Height - 1)
                     : 0.0f;
      const uint8 AOFallback =
          HasAOInput ? static_cast<uint8>(0) : static_cast<uint8>(255);
      const uint8 RoughnessFallback =
          HasRoughnessInput ? static_cast<uint8>(0) : static_cast<uint8>(204);
      const uint8 DisplacementFallback = HasDisplacementInput
                                             ? static_cast<uint8>(0)
                                             : static_cast<uint8>(128);
      const uint8 AOValue = SampleChannel(HasAO ? &AOPixels : nullptr, U, V,
                                          AOChannel, AOFallback);
      const uint8 RoughnessValue =
          SampleChannel(HasRoughness ? &RoughnessPixels : nullptr, U, V,
                        RoughnessChannel, RoughnessFallback);
      const uint8 DisplacementValue =
          SampleChannel(HasDisplacement ? &DisplacementPixels : nullptr, U, V,
                        DisplacementChannel, DisplacementFallback);
      const uint8 OpacityValue =
          SampleChannel(HasOpacity ? &OpacityPixels : nullptr, U, V,
                        OpacityChannel, 255);
      PackedPixels[Y * Width + X] =
          FColor(AOValue, RoughnessValue, DisplacementValue, OpacityValue);
    }
  }
  bool bIsNew = false;
  UTexture2D *PackedTexture = BeginAssetHiveTextureSourceUpdate(
      AssetFolder, TextureAssetName, Width, Height, PackedPixels, bIsNew);
  if (!PackedTexture) return nullptr;
  PackedTexture->CompressionSettings = TC_Masks;
  PackedTexture->CompressionNoAlpha = false;
  PackedTexture->SRGB = false;
  FinishAssetHiveTextureSourceUpdate(PackedTexture, bIsNew);
  return PackedTexture;
}

static UTexture2D *CreatePackedORMTexture(
    const FString &AssetFolder, const FString &TextureAssetName,
    UTexture2D *AOTexture, UTexture2D *RoughnessTexture,
    UTexture2D *MetallicTexture, UTexture2D *SizeRefA, UTexture2D *SizeRefB) {
  FTexturePixels AOPixels;
  FTexturePixels RoughnessPixels;
  FTexturePixels MetallicPixels;
  const bool HasAO = ReadTexturePixels(AOTexture, AOPixels);
  const bool HasRoughness = ReadTexturePixels(RoughnessTexture, RoughnessPixels);
  const bool HasMetallic = ReadTexturePixels(MetallicTexture, MetallicPixels);
  int32 Width = 0;
  int32 Height = 0;
  if (HasAO) {
    Width = AOPixels.Width;
    Height = AOPixels.Height;
  } else if (HasRoughness) {
    Width = RoughnessPixels.Width;
    Height = RoughnessPixels.Height;
  } else if (HasMetallic) {
    Width = MetallicPixels.Width;
    Height = MetallicPixels.Height;
  } else {
    FTexturePixels RefPixels;
    if (ReadTexturePixels(SizeRefA, RefPixels) ||
        ReadTexturePixels(SizeRefB, RefPixels)) {
      Width = RefPixels.Width;
      Height = RefPixels.Height;
    } else {
      Width = 1024;
      Height = 1024;
    }
  }

  TArray<FColor> PackedPixels;
  PackedPixels.SetNumUninitialized(Width * Height);
  for (int32 Y = 0; Y < Height; Y++) {
    for (int32 X = 0; X < Width; X++) {
      const float U =
          Width > 1 ? static_cast<float>(X) / static_cast<float>(Width - 1)
                    : 0.0f;
      const float V =
          Height > 1 ? static_cast<float>(Y) / static_cast<float>(Height - 1)
                     : 0.0f;
      const uint8 AOValue =
          SampleChannel(HasAO ? &AOPixels : nullptr, U, V, 0, 255);
      const uint8 RoughnessValue =
          SampleChannel(HasRoughness ? &RoughnessPixels : nullptr, U, V, 0, 204);
      const uint8 MetallicValue =
          SampleChannel(HasMetallic ? &MetallicPixels : nullptr, U, V, 0, 0);
      PackedPixels[Y * Width + X] = FColor(AOValue, RoughnessValue, MetallicValue, 255);
    }
  }
  bool bIsNew = false;
  UTexture2D *PackedTexture = BeginAssetHiveTextureSourceUpdate(
      AssetFolder, TextureAssetName, Width, Height, PackedPixels, bIsNew);
  if (!PackedTexture) return nullptr;
  PackedTexture->CompressionSettings = TC_Masks;
  PackedTexture->CompressionNoAlpha = true;
  PackedTexture->SRGB = false;
  FinishAssetHiveTextureSourceUpdate(PackedTexture, bIsNew);
  return PackedTexture;
}

// 3D Plants 纹理种类（md §5.2）：Diffuse（D，albedo 代用）/ Normal（N）/
// ORM / OpacityMasked（O，仅 masked 资产）。
enum class EPlantTextureKind { Diffuse, Normal, ORM, OpacityMasked,
                                SubsurfaceColor };

static int32 PlantTextureLimit(const FPlantAssetProfile &Profile, EPlantTextureKind Kind,
                               const FString &Slot, const FString &Role) {
  if (Profile.SubtypeFolder != TEXT("HeroFoliage")) return Profile.TextureMaxSize;
  const bool bTrunk = !NormalizeZionTreeSlotSuffix(Slot).IsEmpty() ||
                      !NormalizeZionTreeSlotSuffix(Role).IsEmpty();
  const bool bDetail = Kind == EPlantTextureKind::Diffuse || Kind == EPlantTextureKind::Normal;
  return bTrunk && bDetail ? Profile.TextureMaxSize : 2048;
}

// 植被纹理预设：Tree / Bush / Grass 1024-2048、HeroFoliage 1024-4096、
// Micro 1024 且不使用 VT；VT 分档（>= 2048 开）。
static void ApplyPlantTexturePreset(UTexture2D *Texture,
                                    EPlantTextureKind Kind,
                                    const FPlantAssetProfile &Profile,
                                    bool bUseVT) {
  if (!Texture) {
    return;
  }
  // 重导入尚未 PostEditChange 时，PlatformData 仍可能是旧尺寸。
  const int32 ActualMax = Texture->Source.IsValid()
      ? FMath::Max(Texture->Source.GetSizeX(), Texture->Source.GetSizeY())
      : FMath::Max(Texture->GetSizeX(), Texture->GetSizeY());
  int32 DesiredSize =
      Profile.TextureMaxSize > 0 ? Profile.TextureMaxSize : ActualMax;
  if (ActualMax > 0) {
    DesiredSize = FMath::Min(DesiredSize, ActualMax);
  }
  Texture->MaxTextureSize = FMath::Clamp(DesiredSize, 256, 8192);
  Texture->MipGenSettings = TMGS_FromTextureGroup;
  Texture->VirtualTextureStreaming =
      bUseVT && Profile.bAllowVirtualTexture &&
      Texture->MaxTextureSize >= FMath::Max(1024, Profile.TextureVTSize);

  switch (Kind) {
  case EPlantTextureKind::Diffuse:
    Texture->CompressionSettings = TC_Default;
    Texture->SRGB = true;
    Texture->CompressionNoAlpha = false;
    Texture->LODGroup = TEXTUREGROUP_World;
    Texture->LossyCompressionAmount = TLCA_Low;
    break;
  case EPlantTextureKind::Normal:
    Texture->CompressionSettings = TC_Normalmap;
    Texture->SRGB = false;
    Texture->CompressionNoAlpha = true;
    Texture->LODGroup = TEXTUREGROUP_WorldNormalMap;
    Texture->LossyCompressionAmount = TLCA_Low;
    break;
  case EPlantTextureKind::SubsurfaceColor:
    // 植被纹理预设（export-3dplants.html）：Emissive / SSC = sRGB + Default(BC1)。
    Texture->CompressionSettings = TC_Default;
    Texture->SRGB = true;
    Texture->CompressionNoAlpha = true;
    Texture->LODGroup = TEXTUREGROUP_World;
    Texture->LossyCompressionAmount = TLCA_Medium;
    break;
  case EPlantTextureKind::ORM:
  case EPlantTextureKind::OpacityMasked:
  default:
    Texture->CompressionSettings = TC_Masks;
    Texture->SRGB = false;
    Texture->CompressionNoAlpha = false;
    Texture->LODGroup = TEXTUREGROUP_World;
    Texture->LossyCompressionAmount = TLCA_Medium;
    break;
  }
}

// 把源贴图逐张落成独立的植被贴图资产（不做 Albedo/NRS 打包）。
static UTexture2D *CreatePlantTextureAsset(const FString &AssetFolder,
                                           const FString &AssetName,
                                           UTexture2D *SourceTexture,
                                           EPlantTextureKind Kind,
                                           const FPlantAssetProfile &Profile,
                                           bool bUseVT) {
  FTexturePixels SourcePixels;
  if (!ReadTexturePixels(SourceTexture, SourcePixels)) {
    return nullptr;
  }
  bool bIsNew = false;
  UTexture2D *Texture = BeginAssetHiveTextureSourceUpdate(
      AssetFolder, AssetName, SourcePixels.Width, SourcePixels.Height,
      SourcePixels.Pixels, bIsNew);
  if (!Texture) {
    return nullptr;
  }
  ApplyPlantTexturePreset(Texture, Kind, Profile, bUseVT);
  FinishAssetHiveTextureSourceUpdate(Texture, bIsNew);
  return Texture;
}


// Match Megascans: opt into VT conversion only when both project switches are on.
static bool IsAssetVirtualTextureImportEnabled() {
  const auto *VirtualTextures = IConsoleManager::Get().FindTConsoleVariableDataInt(
      TEXT("r.VirtualTextures"));
  const auto *AutoImport = IConsoleManager::Get().FindTConsoleVariableDataInt(
      TEXT("r.VT.EnableAutoImport"));
  return VirtualTextures && AutoImport &&
         VirtualTextures->GetValueOnAnyThread() != 0 &&
         AutoImport->GetValueOnAnyThread() != 0;
}

// Keep all overridden samplers compatible, including textures composed after import.
static UMaterialInterface *LoadAssetMaterialParent(
    const TCHAR *BaseName, bool bUseVT, TArray<UTexture *> Textures) {
  const FString ParentName = FString(BaseName) + (bUseVT ? TEXT("_VT") : TEXT(""));
  const FString ParentPath = FString::Printf(
      TEXT("/Game/Common/MaterialInstance/%s.%s"), *ParentName, *ParentName);
  UMaterialInterface *ParentMaterial = LoadObject<UMaterialInterface>(nullptr, *ParentPath);
  if (!ParentMaterial) {
    GAssetHiveImportFailed = true;
    UE_LOG(LogTemp, Error, TEXT("AssetHive: missing parent material: %s"), *ParentPath);
    return nullptr;
  }
  if (bUseVT) {
    for (UTexture *Texture : Textures) {
      if (Texture && !Texture->VirtualTextureStreaming) {
        // Settle any pending import build before toggling VT.
        ForceTextureDataReady(Texture);
        Texture->Modify();
        Texture->PreEditChange(nullptr);
        Texture->VirtualTextureStreaming = true;
        Texture->PostEditChange();
        Texture->MarkPackageDirty();
        FinalizeImportedAsset(Texture);
      }
    }
  }
  for (UTexture *Texture : Textures) {
    ForceTextureDataReady(Texture);
  }
  return ParentMaterial;
}

static UMaterialInstanceConstant *
CreateAssetMaterialInstance(const FString &AssetFolder,
                            const FString &AssetName, UTexture *AlbedoTexture,
                            UTexture *NormalTexture, UTexture *MaskTexture,
                            UTexture *FuzzTexture, bool bUseVT) {
  const bool HasFuzz = FuzzTexture != nullptr;
  UMaterialInterface *ParentMaterial = LoadAssetMaterialParent(
      HasFuzz ? TEXT("MMI_GeneralMat_Fuzz") : TEXT("MMI_GeneralMat"), bUseVT,
      {AlbedoTexture, NormalTexture, MaskTexture, FuzzTexture});
  if (!ParentMaterial) {
    return nullptr;
  }

  const FString MaterialAssetName = FString::Printf(TEXT("MI_%s"), *AssetName);
  const FString MaterialPackagePath = AssetFolder / MaterialAssetName;
  UPackage *MaterialPackage = CreatePackage(*MaterialPackagePath);
  UMaterialInstanceConstant *MaterialInstance =
      FindObject<UMaterialInstanceConstant>(MaterialPackage,
                                            *MaterialAssetName);
  const bool bIsNew = MaterialInstance == nullptr;
  if (!MaterialInstance) {
    MaterialInstance = NewObject<UMaterialInstanceConstant>(
        MaterialPackage, *MaterialAssetName, RF_Public | RF_Standalone);
  }
  if (!MaterialInstance) {
    return nullptr;
  }
  MaterialInstance->SetParentEditorOnly(ParentMaterial);

  if (AlbedoTexture) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(TEXT("Albedo"))), AlbedoTexture);
  }
  if (MaskTexture) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(TEXT("Mask"))), MaskTexture);
  }
  if (NormalTexture) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(TEXT("Normal"))), NormalTexture);
  }
  if (FuzzTexture) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(TEXT("fuzzmap"))), FuzzTexture);
  }

  // Publish the complete parameter set once, after texture compilation.
  UMaterialEditingLibrary::UpdateMaterialInstance(MaterialInstance);
  MaterialInstance->MarkPackageDirty();
  FinalizeImportedAsset(MaterialInstance);
  if (bIsNew) {
    FAssetRegistryModule::AssetCreated(MaterialInstance);
  }
  AssetHiveThumbnailRefresh::Queue(MaterialInstance);
  return MaterialInstance;
}

static FString NormalizeMaterialParameterToken(const FString &Value) {
  FString Token = Value;
  Token.ReplaceInline(TEXT(" "), TEXT(""));
  Token.ReplaceInline(TEXT("_"), TEXT(""));
  return Token.ToLower();
}

// Static switches usually live in the base material graph, while an instance
// only reports the switches it already overrides. Walk the parent chain (with
// a normalized name fallback) so an imported instance can still drive it.
static bool ResolveStaticSwitchParameterName(UMaterialInterface *Material,
                                             const FString &ConfiguredName,
                                             FName &OutName) {
  if (!Material || ConfiguredName.IsEmpty()) {
    return false;
  }
  const FName Configured(ConfiguredName);
  bool bDefaultValue = false;
  FGuid ExpressionGuid;
  if (Material->GetStaticSwitchParameterDefaultValue(
          FHashedMaterialParameterInfo(Configured), bDefaultValue,
          ExpressionGuid)) {
    OutName = Configured;
    return true;
  }
  const FString Wanted = NormalizeMaterialParameterToken(ConfiguredName);
  for (UMaterialInterface *Cursor = Material; Cursor;) {
    TMap<FMaterialParameterInfo, FMaterialParameterMetadata> Parameters;
    Cursor->GetAllParametersOfType(EMaterialParameterType::StaticSwitch,
                                   Parameters);
    for (const TPair<FMaterialParameterInfo, FMaterialParameterMetadata>
             &Parameter : Parameters) {
      const FString Candidate = Parameter.Key.Name.ToString();
      if (Candidate.Equals(ConfiguredName, ESearchCase::IgnoreCase) ||
          NormalizeMaterialParameterToken(Candidate) == Wanted) {
        OutName = Parameter.Key.Name;
        return true;
      }
    }
    UMaterialInstance *Instance = Cast<UMaterialInstance>(Cursor);
    Cursor = Instance ? Instance->Parent : nullptr;
  }
  return false;
}

static UMaterialInstanceConstant *
CreateEnvironmentAssetMaterialInstance(
    const FString &MaterialFolder, const FString &MaterialAssetName,
    const FEnvironmentAssetProfile &Profile, UTexture *AlbedoTexture,
    UTexture *NormalTexture, UTexture *ORMTexture, UTexture *MegaMaskTexture,
    UTexture *OpacityTexture, UTexture *EmissiveTexture, bool bMasked,
    FAssetHiveDependencyPolicy* Policy = nullptr,
    FName OpacityParameterOverride = NAME_None,
    const AssetHiveMaskMaterials::FConfig* MaskConfig = nullptr, UTexture* FullAO = nullptr) {
  UMaterialInstanceConstant* Existing = nullptr;
  if (Policy && Policy->Reuse(MaterialFolder, MaterialAssetName, Existing)) return Existing;
  const bool bUseMaskedParent = bMasked && Profile.bBaseFamily;
  UMaterialInterface *ParentMaterial = MaskConfig ? MaskConfig->Parent : UAssetHiveSettings::GetAssetParentMaterial(
      Profile.TypeKey, bUseMaskedParent);
  if (!ParentMaterial) {
    GAssetHiveImportFailed = true;
    UE_LOG(LogTemp, Error,
           TEXT("AssetHive: missing 3D asset parent material: %s"),
           *UAssetHiveSettings::GetAssetParentMaterialPath(Profile.TypeKey,
                                                           bUseMaskedParent));
    return nullptr;
  }
  for (UTexture *Texture :
       {AlbedoTexture, NormalTexture, ORMTexture, MegaMaskTexture,
        OpacityTexture, EmissiveTexture, FullAO}) {
    ForceTextureDataReady(Texture);
  }

  const FString MaterialPackagePath = MaterialFolder / MaterialAssetName;
  UPackage *MaterialPackage = CreatePackage(*MaterialPackagePath);
  UMaterialInstanceConstant *MaterialInstance =
      FindObject<UMaterialInstanceConstant>(MaterialPackage,
                                            *MaterialAssetName);
  const bool bIsNew = MaterialInstance == nullptr;
  if (!MaterialInstance) {
    MaterialInstance = NewObject<UMaterialInstanceConstant>(
        MaterialPackage, *MaterialAssetName, RF_Public | RF_Standalone);
  }
  if (!MaterialInstance) {
    return nullptr;
  }
  if (MaskConfig) MaterialInstance->ClearParameterValuesEditorOnly();
  MaterialInstance->SetParentEditorOnly(ParentMaterial);

  const FString AlbedoParameter = UAssetHiveSettings::GetAssetAlbedoParameter();
  const FString NormalParameter = UAssetHiveSettings::GetAssetNormalParameter();
  const FString ORMParameter =
      UAssetHiveSettings::GetAssetORMTextureParameter();
  const FString MaskParameter = OpacityParameterOverride.IsNone()
      ? UAssetHiveSettings::GetAssetMaskParameter() : OpacityParameterOverride.ToString();
  const FString MegaMaskParameter = MaskConfig ? TEXT("Mask") :
      UAssetHiveSettings::GetAssetMegaMaskParameter();
  const FString EmissiveParameter =
      UAssetHiveSettings::GetAssetEmissiveParameter(Profile.TypeKey);
  const FString EmissiveSwitch =
      UAssetHiveSettings::GetAssetUseEmissiveSwitch();

  if (AlbedoTexture && !AlbedoParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*AlbedoParameter)), AlbedoTexture);
  }
  if (NormalTexture && !NormalParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*NormalParameter)), NormalTexture);
  }
  if (ORMTexture && !ORMParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*ORMParameter)), ORMTexture);
  }
  if (EmissiveTexture && !EmissiveParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*EmissiveParameter)), EmissiveTexture);
  }
  if (Profile.bMask && MegaMaskTexture && !MegaMaskParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*MegaMaskParameter)), MegaMaskTexture);
  } else if (Profile.bBaseFamily && bMasked && OpacityTexture &&
             !MaskParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*MaskParameter)), OpacityTexture);
  }
  if (!EmissiveSwitch.IsEmpty()) {
    FName EmissiveSwitchName = NAME_None;
    if (ResolveStaticSwitchParameterName(ParentMaterial, EmissiveSwitch,
                                         EmissiveSwitchName)) {
      MaterialInstance->SetStaticSwitchParameterValueEditorOnly(
          FMaterialParameterInfo(EmissiveSwitchName),
          EmissiveTexture != nullptr);
    } else {
      UE_LOG(LogTemp, Warning,
             TEXT("AssetHive: static switch '%s' not found on %s; emissive "
                  "state keeps the parent default"),
             *EmissiveSwitch, *ParentMaterial->GetPathName());
    }
  }

  if (MaskConfig) AssetHiveMaskMaterials::Apply(*MaskConfig, MaterialInstance, FullAO);
  UMaterialEditingLibrary::UpdateMaterialInstance(MaterialInstance);
  MaterialInstance->MarkPackageDirty();
  FinalizeImportedAsset(MaterialInstance);
  if (bIsNew) {
    FAssetRegistryModule::AssetCreated(MaterialInstance);
  }
  AssetHiveThumbnailRefresh::Queue(MaterialInstance);
  return MaterialInstance;
}
// 分辨率由每个 Surface 自己携带，兼容旧客户端仅在 job 上提供档位。
static FString ResolveSurfaceResolution(const TSharedPtr<FJsonObject>& Asset,
	const TSharedPtr<FJsonObject>& Job) {
	FString Resolution;
	if (!Asset->TryGetStringField(TEXT("surfaceResolution"), Resolution)) {
		Job->TryGetStringField(TEXT("resolution"), Resolution);
	}
	Resolution = Resolution.TrimStartAndEnd().ToUpper();
	return Resolution == TEXT("2K") || Resolution == TEXT("4K") ? Resolution : TEXT("1K");
}

static bool IsSurface3DMaterial(const TSharedPtr<FJsonObject>& Asset) {
	FString Type, Mode;
	Asset->TryGetStringField(TEXT("assetType"), Type);
	Asset->TryGetStringField(TEXT("surfaceExportMode"), Mode);
	return Type == TEXT("surface") && Mode == TEXT("3d");
}

static FString WithSurfaceResolutionSuffix(FString Name, const FString& Resolution) {
	for (const TCHAR* Suffix : {TEXT("_1K"), TEXT("_2K"), TEXT("_4K"), TEXT("_8K")}) {
		if (Name.EndsWith(Suffix, ESearchCase::IgnoreCase)) {
			Name.LeftChopInline(3);
			break;
		}
	}
	return Name + TEXT("_") + Resolution;
}

static void ApplySurfaceResolution(UTexture* Texture, const FString& Resolution) {
	// VT 与父材质采样类型必须一致，不跟随全局自动导入开关或源文件大小。
	Texture->MaxTextureSize = Resolution == TEXT("1K") ? 1024 : Resolution == TEXT("4K") ? 4096 : 2048;
	Texture->VirtualTextureStreaming = Resolution != TEXT("1K");
	Texture->MipGenSettings = TMGS_FromTextureGroup;
}

static FString GetSurfaceParentPath(const FString& Resolution) {
	return Resolution == TEXT("1K")
		? TEXT("/Game/MaterialLibrary/Environment/MI_Tiling/MI_Env_Tiling_Simple.MI_Env_Tiling_Simple")
		: UAssetHiveSettings::GetSurfaceParentMaterialPath();
}

static UMaterialInterface *LoadSurfaceMaterialParent(
    const TArray<UTexture *> &Textures, const FString& Resolution) {
  const FString ParentPath = GetSurfaceParentPath(Resolution);
  UMaterialInterface *ParentMaterial =
      LoadObject<UMaterialInterface>(nullptr, *ParentPath);
  if (!ParentMaterial) {
    GAssetHiveImportFailed = true;
    UE_LOG(LogTemp, Error, TEXT("AssetHive: missing Surface parent material: %s"),
           *ParentPath);
    return nullptr;
  }
  for (UTexture *Texture : Textures) {
    ForceTextureDataReady(Texture);
  }
  return ParentMaterial;
}

static UMaterialInterface *LoadDecalMaterialParent(
    const TArray<UTexture *> &Textures, const FString &DecalParentMode) {
  UMaterialInterface *ParentMaterial =
      UAssetHiveSettings::GetDecalParentMaterial(DecalParentMode);
  if (!ParentMaterial) {
    GAssetHiveImportFailed = true;
    UE_LOG(LogTemp, Error, TEXT("AssetHive: missing Decal parent material: %s"),
           *UAssetHiveSettings::GetDecalParentMaterialPath(DecalParentMode));
    return nullptr;
  }
  for (UTexture *Texture : Textures) {
    ForceTextureDataReady(Texture);
  }
  return ParentMaterial;
}

static UMaterialInstanceConstant *CreateSurfaceMaterialInstance(
    const FString &MaterialFolder, const FString &AssetName, int32 GroupId,
    UTexture *BCRTexture, UTexture *NormalTexture, UTexture *AOTexture,
    UTexture *MetallicTexture, UTexture *EmissiveTexture, double BaseTiling,
	const FString& Resolution) {
  UMaterialInterface *ParentMaterial = LoadSurfaceMaterialParent(
      {BCRTexture, NormalTexture, AOTexture, MetallicTexture, EmissiveTexture}, Resolution);
  if (!ParentMaterial) {
    return nullptr;
  }
  const UAssetHiveSettings *Settings = GetDefault<UAssetHiveSettings>();
  const FString MaterialAssetName =
      WithSurfaceResolutionSuffix(UAssetHiveSettings::GetSurfaceMaterialName(AssetName, GroupId), Resolution);
  const FString MaterialPackagePath = MaterialFolder / MaterialAssetName;
  UPackage *MaterialPackage = CreatePackage(*MaterialPackagePath);
  UMaterialInstanceConstant *MaterialInstance =
      FindObject<UMaterialInstanceConstant>(MaterialPackage, *MaterialAssetName);
  const bool bIsNew = MaterialInstance == nullptr;
  if (!MaterialInstance) {
    MaterialInstance = NewObject<UMaterialInstanceConstant>(
        MaterialPackage, *MaterialAssetName, RF_Public | RF_Standalone);
  }
  if (!MaterialInstance) {
    return nullptr;
  }
  MaterialInstance->SetParentEditorOnly(ParentMaterial);

  const bool bRegular = Resolution == TEXT("1K");
  const FString BCRParameter = bRegular ? TEXT("BCR") : Settings->SurfaceBCRParameter.TrimStartAndEnd();
  const FString NormalParameter = bRegular ? TEXT("Normal") : Settings->SurfaceNormalParameter.TrimStartAndEnd();
  const FString AOParameter = bRegular ? TEXT("AO") : Settings->SurfaceAOParameter.TrimStartAndEnd();
  const FString MetallicParameter = bRegular ? TEXT("Metallic") : Settings->SurfaceMetallicParameter.TrimStartAndEnd();
  const FString EmissiveParameter = Settings->SurfaceEmissiveParameter.TrimStartAndEnd();
  const FString MetallicSwitch = Settings->SurfaceUseMetallicSwitch.TrimStartAndEnd();
  const FString EmissiveSwitch = Settings->SurfaceUseEmissiveSwitch.TrimStartAndEnd();
  const FString TilingParameter = Settings->SurfaceTilingParameter.TrimStartAndEnd();

  if (BCRTexture && !BCRParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*BCRParameter)), BCRTexture);
  }
  if (NormalTexture && !NormalParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*NormalParameter)), NormalTexture);
  }
  if (AOTexture && !AOParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*AOParameter)), AOTexture);
  }
  // Metallic 由导出侧判定"存在且非全 0"后才下发；没有时保留母材质默认值。
  if (MetallicTexture && !MetallicParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*MetallicParameter)), MetallicTexture);
  }
  if (!MetallicSwitch.IsEmpty()) {
    MaterialInstance->SetStaticSwitchParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*MetallicSwitch)), MetallicTexture != nullptr);
  }
  if (EmissiveTexture && !EmissiveParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*EmissiveParameter)), EmissiveTexture);
  }
  if (!EmissiveSwitch.IsEmpty()) {
    MaterialInstance->SetStaticSwitchParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*EmissiveSwitch)), EmissiveTexture != nullptr);
  }
  if (!TilingParameter.IsEmpty()) {
    const float Tiling = FMath::Max(0.0001f, static_cast<float>(BaseTiling));
    MaterialInstance->SetVectorParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*TilingParameter)),
        FLinearColor(Tiling, Tiling, 0.0f, 0.0f));
  }

  UMaterialEditingLibrary::UpdateMaterialInstance(MaterialInstance);
  MaterialInstance->MarkPackageDirty();
  FinalizeImportedAsset(MaterialInstance);
  if (bIsNew) {
    FAssetRegistryModule::AssetCreated(MaterialInstance);
  }
  AssetHiveThumbnailRefresh::Queue(MaterialInstance);
  return MaterialInstance;
}

// SSC（SubsurfaceColor）纹理参数名在不同植被母材质上命名不同：
// GrassBend Opaque / Masked (MI_Env_GrassBend_ST_VT / MI_Env_GrassBend_Masked_ST_VT) use SubsurfaceColor_VT.
// Tree / Bush / Grass（M_Env_Tree_ST 等）用 SubsurfaceColor_VT。
// 这里先在父材质链上解析真实存在的纹理参数，避免写入不存在的参数。
static bool ResolvePlantSubsurfaceParameterName(UMaterialInterface *Material,
                                                const FString &ConfiguredName,
                                                FName &OutName) {
  if (!Material || ConfiguredName.IsEmpty()) {
    return false;
  }
  const TCHAR *FallbackNames[] = {TEXT("SubsurfaceColor_VT"),
                                  TEXT("SubsurfaceColor"),
                                  TEXT("Subsurface_VT"), TEXT("Subsurface")};
  TArray<FString> Candidates;
  Candidates.Add(ConfiguredName);
  for (const TCHAR *FallbackName : FallbackNames) {
    Candidates.Add(FString(FallbackName));
  }
  for (UMaterialInterface *Cursor = Material; Cursor;) {
    TMap<FMaterialParameterInfo, FMaterialParameterMetadata> Parameters;
    Cursor->GetAllParametersOfType(EMaterialParameterType::Texture, Parameters);
    for (const FString &Candidate : Candidates) {
      for (const TPair<FMaterialParameterInfo, FMaterialParameterMetadata>
               &Parameter : Parameters) {
        if (Parameter.Key.Name.ToString().Equals(Candidate,
                                                 ESearchCase::IgnoreCase)) {
          OutName = Parameter.Key.Name;
          return true;
        }
      }
    }
    UMaterialInstance *Instance = Cast<UMaterialInstance>(Cursor);
    Cursor = Instance ? Instance->Parent : nullptr;
  }
  return false;
}

static TSharedPtr<FJsonObject> GetZionWindObject(
    const TSharedPtr<FJsonObject> &Object, const TCHAR *Field) {
  const TSharedPtr<FJsonObject> *Child = nullptr;
  return Object.IsValid() && Object->TryGetObjectField(Field, Child) && Child
             ? *Child : nullptr;
}

static bool HasZionNativeWindParameters(const TSharedPtr<FJsonObject> &Profile) {
  for (const TCHAR *Field : {TEXT("scalarParameters"), TEXT("staticSwitchParameters")}) {
    const TSharedPtr<FJsonObject> Values = GetZionWindObject(Profile, Field);
    if (!Values.IsValid()) continue;
    for (const auto &Entry : Values->Values) {
      // UE 5.8 的 JSON 键可能为 FSharedString，先复制为兼容新旧存储的 FString。
      const FString KeyName(*Entry.Key);
      if (KeyName.Len() > 256 || KeyName.TrimStartAndEnd().IsEmpty()) continue;
      double Number = 0;
      bool Flag = false;
      if (Entry.Value.IsValid() &&
          ((Entry.Value->Type == EJson::Number && Entry.Value->TryGetNumber(Number) &&
            FMath::IsFinite(Number) && FMath::Abs(Number) <= MAX_flt) ||
           (Entry.Value->Type == EJson::Boolean && Entry.Value->TryGetBool(Flag)))) {
        return true;
      }
    }
  }
  const TArray<TSharedPtr<FJsonValue>> *Materials = nullptr;
  if (Profile.IsValid() && Profile->TryGetArrayField(TEXT("materials"), Materials) && Materials) {
    for (const auto &Value : *Materials) {
      if (Value.IsValid() && Value->Type == EJson::Object &&
          HasZionNativeWindParameters(Value->AsObject())) return true;
    }
  }
  return false;
}

static TSharedPtr<FJsonObject> FindZionNativeWindMaterial(
    const TSharedPtr<FJsonObject> &Profile, const FStaticMaterial &Slot,
    int32 *OutMaterialIndex = nullptr, bool *OutAmbiguous = nullptr) {
  if (OutMaterialIndex) *OutMaterialIndex = INDEX_NONE;
  if (OutAmbiguous) *OutAmbiguous = false;
  const TArray<TSharedPtr<FJsonValue>> *Materials = nullptr;
  if (!Profile.IsValid() || !Profile->TryGetArrayField(TEXT("materials"), Materials) || !Materials) return nullptr;
  // 原始导入名存在时即为风条目身份，不能被显示名指向的另一条记录替换。
  const FName SlotNames[] = {Slot.ImportedMaterialSlotName.IsNone()
                                ? Slot.MaterialSlotName : Slot.ImportedMaterialSlotName};
  for (const bool bSanitized : {false, true}) {
    for (const FName SlotName : SlotNames) {
      if (SlotName.IsNone()) continue;
      const FString SlotKey = bSanitized ? MakeSafeObjectName(SlotName.ToString())
                                         : SlotName.ToString().TrimStartAndEnd();
      int32 MatchIndex = INDEX_NONE;
      for (int32 Index = 0; Index < Materials->Num(); ++Index) {
        const auto &Value = (*Materials)[Index];
        if (!Value.IsValid() || Value->Type != EJson::Object) continue;
        FString Name;
        if (!Value->AsObject()->TryGetStringField(TEXT("name"), Name) ||
            Name.IsEmpty() || Name.Len() > 256) continue;
        const FString Key = bSanitized ? MakeSafeObjectName(Name) : Name.TrimStartAndEnd();
        if (!Key.Equals(SlotKey, ESearchCase::IgnoreCase)) continue;
        if (MatchIndex != INDEX_NONE) {
          if (OutAmbiguous) *OutAmbiguous = true;
          return nullptr;
        }
        MatchIndex = Index;
      }
      if (MatchIndex != INDEX_NONE) {
        if (OutMaterialIndex) *OutMaterialIndex = MatchIndex;
        return (*Materials)[MatchIndex]->AsObject();
      }
    }
  }
  return nullptr;
}

// 仅存在 UV 通道数量不代表原生 Branch2；还需要 JSON 声明和有效的实际 UV3 数据。
static bool HasZionNativeUV3(UStaticMesh *Mesh) {
  if (!Mesh || Mesh->GetNumSourceModels() == 0) return false;
  TArray<TArray<FVector2f>> Lods;
  for (int32 Lod = 0; Lod < Mesh->GetNumSourceModels(); ++Lod) {
    const FMeshDescription *Description = Mesh->GetMeshDescription(Lod);
    if (!Description || Description->VertexInstances().Num() == 0) return false;
    const FStaticMeshConstAttributes Attributes(*Description);
    const TVertexInstanceAttributesConstRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
    if (UVs.GetNumChannels() < 4) return false;
    auto &Values = Lods.AddDefaulted_GetRef();
    Values.Reserve(Description->VertexInstances().Num());
    for (const FVertexInstanceID Vertex : Description->VertexInstances().GetElementIDs()) {
      const FVector2f UV = UVs.Get(Vertex, 3);
      Values.Add(UV);
    }
  }
  return AssetHiveZionPlantReuse::HasValidUV3(Lods);
}

static bool ResolveZionNativeUV3(const TSharedPtr<FJsonObject> &Profile,
                                 const TSharedPtr<FJsonObject> &Material,
                                 bool bHasUV3, bool &bHasDeclaration) {
  return AssetHiveZionPlantReuse::WantsRemappedUV3(Profile, Material, bHasDeclaration) && bHasUV3;
}

// 风条目和 UV3 只参与内部身份；可见资产名只在真正重名时追加普通序号。
static FString ReserveZionPlantMaterialName(
    const FString &BaseName, const FString &InstanceKey,
    TMap<FString, FString> &NamesByIdentity, TSet<FName> &UsedNames) {
  if (const FString *Existing = NamesByIdentity.Find(InstanceKey)) return *Existing;
  FString Name = BaseName;
  int32 Index = 2;
  while (UsedNames.Contains(FName(*Name))) {
    Name = FString::Printf(TEXT("%s_%02d"), *BaseName, Index++);
  }
  UsedNames.Add(FName(*Name));
  NamesByIdentity.Add(InstanceKey, Name);
  return Name;
}

static void ApplyZionNativeWindParameters(
    UMaterialInstanceConstant *Instance, const TSharedPtr<FJsonObject> &Profile,
    const TSharedPtr<FJsonObject> &Material, bool bHasUV3) {
  if (!Instance || !Instance->Parent) return;
  TMap<FMaterialParameterInfo, FMaterialParameterMetadata> Scalars;
  Instance->Parent->GetAllParametersOfType(EMaterialParameterType::Scalar, Scalars);
  TArray<FMaterialParameterInfo> Switches;
  TArray<FGuid> SwitchIds;
  Instance->Parent->GetAllStaticSwitchParameterInfo(Switches, SwitchIds);
  TSet<FString> Missing;
  int32 Applied = 0;
  // Reset stale instance overrides on reimport. Explicit file and slot formats take precedence below.
  const FMaterialParameterInfo ModeParameter(AssetHivePlantWind::ScalarUV3BoundsMode);
  if (Scalars.Contains(ModeParameter)) {
    Instance->SetScalarParameterValueEditorOnly(ModeParameter, AssetHivePlantWind::DefaultUV3BoundsMode);
    ++Applied;
  }
  const FName OpacitySwitch(*UAssetHiveSettings::GetPlantUseOpacityMaskedSwitch());
  for (const auto &Source : {Profile, Material}) {
    if (const auto Values = GetZionWindObject(Source, TEXT("scalarParameters"))) {
      for (const auto &Entry : Values->Values) {
        const FString KeyName(*Entry.Key);
        if (KeyName.Len() > 256 || KeyName.TrimStartAndEnd().IsEmpty()) continue;
        double Value = 0;
        if (!Entry.Value.IsValid() || Entry.Value->Type != EJson::Number ||
            !Entry.Value->TryGetNumber(Value) || !FMath::IsFinite(Value) || FMath::Abs(Value) > MAX_flt) continue;
        bool bFound = false;
        for (const auto &Parameter : Scalars) {
          if (Parameter.Key.Name == FName(*KeyName)) {
            Instance->SetScalarParameterValueEditorOnly(Parameter.Key, static_cast<float>(Value));
            bFound = true;
            ++Applied;
          }
        }
        if (!bFound) Missing.Add(KeyName);
      }
    }
    if (const auto Values = GetZionWindObject(Source, TEXT("staticSwitchParameters"))) {
      for (const auto &Entry : Values->Values) {
        const FString KeyName(*Entry.Key);
        if (KeyName.Len() > 256 || KeyName.TrimStartAndEnd().IsEmpty()) continue;
        bool Value = false;
        const FName Name(*KeyName);
        // 透贴与混合模式由实际 Opacity 决定，风文件不能覆盖这两个独立规则。
        if (Name == OpacitySwitch || Name == FName(TEXT("Masked")) ||
            !Entry.Value.IsValid() || Entry.Value->Type != EJson::Boolean || !Entry.Value->TryGetBool(Value)) continue;
        bool bFound = false;
        for (const auto &Parameter : Switches) {
          if (Parameter.Name == Name) {
            Instance->SetStaticSwitchParameterValueEditorOnly(Parameter, Value);
            bFound = true;
            ++Applied;
          }
        }
        if (!bFound) Missing.Add(KeyName);
      }
    }
  }
  bool bHasUV3Declaration = false;
  const bool bUseUV3 = ResolveZionNativeUV3(Profile, Material, bHasUV3, bHasUV3Declaration);
  for (const auto &Parameter : Switches) {
    if (Parameter.Name == FName(AssetHivePlantWind::SwitchUseRemappedUV3) ||
        (bHasUV3Declaration &&
         (Parameter.Name == FName(AssetHivePlantWind::SwitchBranch2Enable) ||
          Parameter.Name == FName(AssetHivePlantWind::SwitchHasBranch2Data)))) {
      Instance->SetStaticSwitchParameterValueEditorOnly(Parameter, bUseUV3);
      ++Applied;
    }
  }
  bool bDeclared = false;
  if (!bHasUV3 && ResolveZionNativeUV3(Profile, Material, true, bDeclared)) {
    UE_LOG(LogTemp, Warning, TEXT("AssetHive: %s 的 Wind JSON 声明 UV3，但网格 LOD 缺少有效数据，已关闭 UV3/Branch2"),
           *Instance->GetName());
  }
  if (Applied > 0) {
    UMaterialEditingLibrary::UpdateMaterialInstance(Instance);
    Instance->MarkPackageDirty();
    FinalizeImportedAsset(Instance);
    AssetHiveThumbnailRefresh::Queue(Instance);
  }
  if (Missing.Num() > 0) {
    UE_LOG(LogTemp, Warning, TEXT("AssetHive: %s 的父材质缺少 %d 个 Wind JSON 参数，未写入不存在的参数"),
           *Instance->GetName(), Missing.Num());
  }
  UE_LOG(LogTemp, Log, TEXT("AssetHive: %s 应用原生风参数 %d 项，UV3=%s"),
         *Instance->GetName(), Applied, bUseUV3 ? TEXT("Branch2") : TEXT("关闭"));
}

// UPackage returns a metadata pointer in older supported engines and a reference in 5.8.
template <typename T> static auto &PlantPackageMetadata(T &&Value) {
  if constexpr (std::is_pointer_v<std::remove_reference_t<T>>) {
    return *Value;
  } else {
    return Value;
  }
}

// The five Zion ST masters select one texture bank for the whole material via Use VT.
// Keep the texture budget of the smallest input when source maps straddle the VT threshold.
static void MatchPlantWindTextureStreaming(std::initializer_list<UTexture *> Textures,
                                          const TSet<const UObject*>& Kept) {
  bool bHasRegular = false;
  for (const UTexture *Texture : Textures) {
    bHasRegular |= Texture && !Texture->VirtualTextureStreaming;
  }
  if (!bHasRegular) return;
  for (UTexture *Texture : Textures) {
    if (!Texture || !Texture->VirtualTextureStreaming || Kept.Contains(Texture)) continue;
    ForceTextureDataReady(Texture);
    Texture->Modify();
    Texture->PreEditChange(nullptr);
    Texture->VirtualTextureStreaming = false;
    Texture->PostEditChange();
    FinalizeImportedAsset(Texture);
  }
}

static UMaterialInstanceConstant *
CreatePlantMaterialInstance(const FString &AssetFolder,
                            const FString &AssetName, UTexture *DiffuseTexture,
                            UTexture *NormalTexture, UTexture *ORMTexture,
                            UTexture *OpacityMaskTexture,
                            UTexture *SubsurfaceTexture,
                            const FString &MaterialRole, bool bUseVT,
                            bool bOpaque = false,
                            EPlantSyntheticWind SyntheticWind =
                                EPlantSyntheticWind::None,
                            const FString &ParentMaterialOverride = FString(),
                            bool bAutoMasked = false, float PlantHeightCm = 0.f,
                            const FJsonObject* VerifiedLayers = nullptr,
                            const FPlantBranch2Bounds& DecodeBounds = {},
                            bool bForceMasked = false, bool bStaticBillboard = false,
                            bool bOpacityInDiffuseAlpha = false, FAssetHiveDependencyPolicy* Policy = nullptr) {
  const bool bBillboard = MaterialRole.Equals(TEXT("billboard"), ESearchCase::IgnoreCase);
  const FString MaterialAssetName = UAssetHiveSettings::GetPlantMaterialName(AssetName, bBillboard, bOpaque);
  UMaterialInstanceConstant* Existing = nullptr;
  if (Policy && Policy->Reuse(AssetFolder, MaterialAssetName, Existing)) return Existing;
  // Shared 与普通 LOD 使用相同预设和株高缩放，保证切换时整体运动一致。
  const EPlantSyntheticWind WindStyle = SyntheticWind;
  const bool bSyntheticWind = WindStyle != EPlantSyntheticWind::None;
  bool bSyntheticWindBranch2 = HasSyntheticBranch2(WindStyle);
  if (bSyntheticWind && VerifiedLayers) VerifiedLayers->TryGetBoolField(TEXT("hasSecondary"),bSyntheticWindBranch2);
  FString ParentPath;
  UMaterialInterface *ParentMaterial = nullptr;
  // 标签只切换父材质，原生 FBX/ST9 的风数据由源资产提供，不在这里请求合成风。
  if (!ParentMaterialOverride.IsEmpty()) {
    ParentPath = ParentMaterialOverride;
    ParentMaterial = LoadObject<UMaterialInterface>(nullptr, *ParentPath);
  } else if (WindStyle == EPlantSyntheticWind::Tree || WindStyle == EPlantSyntheticWind::Palm) {
    ParentPath = ResolveTreeWindParent(FString(), FString(), nullptr);
    ParentMaterial = LoadObject<UMaterialInterface>(nullptr, *ParentPath);
  } else if (bSyntheticWind) {
    if (WindStyle == EPlantSyntheticWind::Fern) {
      // Fern 预设：每片叶一个风单元 + 最多 branch1（UV1/UV2）；父材质可由
      // Project Settings → AssetHive → Plant Material 的 Fern 项覆盖。
      ParentPath = UAssetHiveSettings::GetPlantFernSTParentMaterialPath(bUseVT);
      ParentMaterial = UAssetHiveSettings::GetPlantFernSTParentMaterial(bUseVT);
    } else {
      ParentPath = WindStyle == EPlantSyntheticWind::Branch1Branch2UV3
                       ? UAssetHiveSettings::GetPlantBushSTParentMaterialPath(bUseVT)
                       : UAssetHiveSettings::GetPlantGrassSTParentMaterialPath(bUseVT);
      ParentMaterial =
          WindStyle == EPlantSyntheticWind::Branch1Branch2UV3
              ? UAssetHiveSettings::GetPlantBushSTParentMaterial(bUseVT)
              : UAssetHiveSettings::GetPlantGrassSTParentMaterial(bUseVT);
    }
  } else if (bOpaque) {
    ParentPath = UAssetHiveSettings::GetPlantOpaqueParentMaterialPath(bUseVT);
    ParentMaterial = UAssetHiveSettings::GetPlantOpaqueParentMaterial(bUseVT);
  } else {
    ParentPath = UAssetHiveSettings::GetPlantParentMaterialPath(false);
    ParentMaterial =
        UAssetHiveSettings::GetPlantParentMaterial(false, bUseVT);
  }
  if (bBillboard) {
    ParentPath = ResolvePlantBillboardParentPath(ParentMaterial ? ParentMaterial->GetPathName() : ParentPath);
    ParentMaterial = LoadObject<UMaterialInterface>(nullptr, *ParentPath);
  }
  if (!ParentMaterial) {
    GAssetHiveImportFailed = true;
    UE_LOG(LogTemp, Error, TEXT("AssetHive: missing Plant %s parent material: %s"),
           !ParentMaterialOverride.IsEmpty()
               ? TEXT("Zion Plant")
               : bSyntheticWind
               ? TEXT("SpeedTree Wind")
               : (bOpaque ? TEXT("Opaque")
                          : (bBillboard ? TEXT("Billboard") : TEXT("Atlas"))),
           *ParentPath);
    return nullptr;
  }
  for (UTexture *Texture :
       {DiffuseTexture, NormalTexture, ORMTexture, OpacityMaskTexture,
        SubsurfaceTexture}) {
    ForceTextureDataReady(Texture);
  }

  const FString MaterialPackagePath = AssetFolder / MaterialAssetName;
  UPackage *MaterialPackage = CreatePackage(*MaterialPackagePath);
  UMaterialInstanceConstant *MaterialInstance =
      FindObject<UMaterialInstanceConstant>(MaterialPackage,
                                            *MaterialAssetName);
  const bool bIsNew = MaterialInstance == nullptr;
  if (!MaterialInstance) {
    MaterialInstance = NewObject<UMaterialInstanceConstant>(
        MaterialPackage, *MaterialAssetName, RF_Public | RF_Standalone);
  }
  if (!MaterialInstance) {
    return nullptr;
  }
  MaterialInstance->SetParentEditorOnly(ParentMaterial);

  auto &Metadata = PlantPackageMetadata(MaterialPackage->GetMetaData());
  Metadata.SetValue(MaterialInstance, TEXT("AssetHivePlantMaterialRole"), bBillboard ? TEXT("billboard") : TEXT("atlas"));
  const FName ForcedMaskedTag(TEXT("AssetHiveNaniteMasked"));
  const bool bWasForcedMasked = Metadata.HasValue(MaterialInstance, ForcedMaskedTag);
  if (bForceMasked) Metadata.SetValue(MaterialInstance, ForcedMaskedTag, TEXT("1"));
  else if (bWasForcedMasked) Metadata.RemoveValue(MaterialInstance, ForcedMaskedTag);
  const bool bUseDiffuseAlpha = !bOpaque && bOpacityInDiffuseAlpha && DiffuseTexture;
  const bool bUseOpacityMasked = !bOpaque && !bUseDiffuseAlpha && OpacityMaskTexture;
  if (bOpaque) {
    // The transparency mask is already cut into the geometry, so the variant
    // renders as a true Opaque surface instead of Masked.
    // UMaterialInstance exposes BasePropertyOverrides as a public property;
    // UpdateMaterialInstance() below pushes it through UpdateStaticPermutation().
    FMaterialInstanceBasePropertyOverrides &Overrides =
        MaterialInstance->BasePropertyOverrides;
    Overrides.bOverride_BlendMode = true;
    Overrides.BlendMode = BLEND_Opaque;
  } else if (bForceMasked || bAutoMasked || bWasForcedMasked) {
    // Clear the importer's forced override when returning to inherited blending.
    FMaterialInstanceBasePropertyOverrides &Overrides =
        MaterialInstance->BasePropertyOverrides;
    Overrides.bOverride_BlendMode = bForceMasked || (bAutoMasked && (bUseOpacityMasked || bUseDiffuseAlpha));
    if (Overrides.bOverride_BlendMode) {
      Overrides.BlendMode = BLEND_Masked;
    }
  }

  // 植被材质参数（md §5.2）：Diffuse（albedo 代用）/ Normal / ORM /
  // OpacityMasked（masked 资产）/ SubsurfaceColor（SSC，Megascans Translucency），
  // 默认名对齐项目 GrassBend 母材质（M_Env_GrassBend_ST）。
  bool bParentUsesVT = false;
  FGuid VTId;
  const FMaterialParameterInfo VTSwitch(TEXT("Use VT"));
  UTexture *BankTexture = nullptr;
  for (UTexture *Texture : {DiffuseTexture, NormalTexture, ORMTexture, SubsurfaceTexture, OpacityMaskTexture}) {
    if (Texture) { BankTexture = Texture; break; }
  }
  const bool bSelectTextureBank = (bSyntheticWind || !ParentMaterialOverride.IsEmpty()) && BankTexture &&
      ParentMaterial->GetStaticSwitchParameterValue(VTSwitch, bParentUsesVT, VTId);
  const bool bUseVirtualBank = bSelectTextureBank && BankTexture->VirtualTextureStreaming;
  if (bSelectTextureBank) {
    MaterialInstance->SetStaticSwitchParameterValueEditorOnly(VTSwitch, bUseVirtualBank);
  }
  const auto TextureParameter = [&](FString Name) {
    if (!bSelectTextureBank || Name.IsEmpty()) return Name;
    FString Regular = Name;
    Regular.RemoveFromEnd(TEXT("_VT"), ESearchCase::IgnoreCase);
    const FString Virtual = Regular + TEXT("_VT");
    const FString &Active = bUseVirtualBank ? Virtual : Regular;
    UTexture *DefaultTexture = nullptr;
    if (!ParentMaterial->GetTextureParameterValue(FMaterialParameterInfo(FName(*Active)), DefaultTexture)) return Name;
    // An existing instance may still hold a texture from a previous export in the other bank.
    const FName Inactive(*(bUseVirtualBank ? Regular : Virtual));
    MaterialInstance->TextureParameterValues.RemoveAll([&](const FTextureParameterValue &P) {
      return P.ParameterInfo == FMaterialParameterInfo(Inactive);
    });
    return Active;
  };
  const FString DiffuseParameter = TextureParameter(UAssetHiveSettings::GetPlantDiffuseParameter());
  const FString NormalParameter = TextureParameter(UAssetHiveSettings::GetPlantNormalParameter());
  const FString ORMParameter = TextureParameter(UAssetHiveSettings::GetPlantORMParameter());
  const FString OpacityMaskedParameter = TextureParameter(UAssetHiveSettings::GetPlantOpacityMaskedParameter());
  FName SubsurfaceParameterName;
  const bool bHasSubsurfaceParameter = ResolvePlantSubsurfaceParameterName(
      ParentMaterial, TextureParameter(UAssetHiveSettings::GetPlantSubsurfaceParameter()),
      SubsurfaceParameterName);
  if (DiffuseTexture && !DiffuseParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*DiffuseParameter)), DiffuseTexture);
  }
  if (NormalTexture && !NormalParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*NormalParameter)), NormalTexture);
  }
  if (ORMTexture && !ORMParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*ORMParameter)), ORMTexture);
  }
  if (bUseOpacityMasked && !OpacityMaskedParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*OpacityMaskedParameter)),
        OpacityMaskTexture);
  } else if (bOpacityInDiffuseAlpha && !OpacityMaskedParameter.IsEmpty()) {
    // 重导入时释放旧独立透贴的两个采样槽，透明度由 Diffuse.A 提供。
    FString Regular = OpacityMaskedParameter;
    Regular.RemoveFromEnd(TEXT("_VT"), ESearchCase::IgnoreCase);
    const FMaterialParameterInfo RegularSlot{FName(*Regular)};
    const FMaterialParameterInfo VirtualSlot{FName(*(Regular + TEXT("_VT")))};
    MaterialInstance->TextureParameterValues.RemoveAll([&](const FTextureParameterValue &P) {
      return P.ParameterInfo == RegularSlot || P.ParameterInfo == VirtualSlot;
    });
  }
  // SSC 槽位：Megascans 植被的 Translucency（T）贴图；Opaque 裁切变体同样需要。
  if (SubsurfaceTexture) {
    if (bHasSubsurfaceParameter) {
      MaterialInstance->SetTextureParameterValueEditorOnly(
          FMaterialParameterInfo(SubsurfaceParameterName), SubsurfaceTexture);
    } else {
      UE_LOG(LogTemp, Warning,
             TEXT("AssetHive: %s has no SubsurfaceColor texture parameter ")
             TEXT("(configured '%s'); SSC texture not assigned."),
             *ParentPath,
             *UAssetHiveSettings::GetPlantSubsurfaceParameter());
    }
  }
  const FString OpacityMaskedSwitch =
      UAssetHiveSettings::GetPlantUseOpacityMaskedSwitch();
  if (!OpacityMaskedSwitch.IsEmpty()) {
    MaterialInstance->SetStaticSwitchParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*OpacityMaskedSwitch)), bUseOpacityMasked);
  }

  // A reused MI can move from a manual preset back to Auto/None. Release only
  // wind overrides owned by this importer, leaving texture and opacity edits intact.
  const FName WindTag(TEXT("AssetHiveSyntheticWind"));
  const bool bHadPreset = !bIsNew && Metadata.HasValue(MaterialInstance, WindTag);
  // Older generated instances had no ownership tag. Their complete fixed scalar
  // signature distinguishes them from authored ST material instances.
  const TPair<FName, float> LegacyScalars[] = {
      {TEXT("xMin"), 0.f}, {TEXT("xMax"), 1.f}, {TEXT("yMin"), 0.f}, {TEXT("yMax"), 16.f},
      {TEXT("wMin"), 0.f}, {TEXT("wMax"), 1.f}, {TEXT("Branch1Bend"), 2.f},
      {TEXT("Branch1Oscillation"), 20.f}, {TEXT("Branch1StretchLimit"), 0.5f},
      {TEXT("SharedBend"), 10.f}, {TEXT("SharedOscillation"), 35.f}};
  bool bLegacyPreset = !bIsNew && !bSyntheticWind && !bHadPreset;
  if (bLegacyPreset) {
    for (const auto &Legacy : LegacyScalars) {
      if (!MaterialInstance->ScalarParameterValues.ContainsByPredicate([&](const FScalarParameterValue &P) {
            return P.ParameterInfo == FMaterialParameterInfo(Legacy.Key) && P.ParameterValue == Legacy.Value;
          })) {
        bLegacyPreset = false;
        break;
      }
    }
  }
  if (bSyntheticWind || bHadPreset || bLegacyPreset) {
    auto Motion = AssetHivePlantWind::MotionAmplitudes(WindStyle);
    bool bRipple = Motion.RippleSpeed > 0.f;
    if (bSyntheticWind && VerifiedLayers) {
      VerifiedLayers->TryGetBoolField(TEXT("hasTerminal"),bRipple);
      const auto Herb=AssetHivePlantWind::MotionAmplitudes(EPlantSyntheticWind::Herb);
      if (bSyntheticWindBranch2 && Motion.Secondary.Bend==0.f) Motion.Secondary=Herb.Secondary;
      if (bRipple && Motion.RippleSpeed==0.f) {
        Motion.RipplePlanar=Herb.RipplePlanar; Motion.RippleDirectional=Herb.RippleDirectional;
        Motion.RippleSpeed=Herb.RippleSpeed; Motion.RippleIndependence=Herb.RippleIndependence;
      }
    }
    const float HeightScale = PlantHeightCm > KINDA_SMALL_NUMBER ? PlantHeightCm / Motion.ReferenceHeight : 1.f;
    const float Scale = HeightScale * Motion.ScanResponse;
    const TPair<FName, bool> Switches[] = {
        {TEXT("SharedEnable"), true}, {AssetHivePlantWind::SwitchBranch1Enable, true},
        {AssetHivePlantWind::SwitchBranch2Enable, bSyntheticWindBranch2},
        {AssetHivePlantWind::SwitchHasBranch2Data, bSyntheticWindBranch2},
        {AssetHivePlantWind::SwitchUseRemappedUV3, bSyntheticWindBranch2},
        {AssetHivePlantWind::SwitchRippleEnable, bRipple}, {TEXT("RippleShimmerEnable"), bRipple}};
    TArray<TPair<FName, float>> Scalars = {
        {AssetHivePlantWind::ScalarPositionMin, DecodeBounds.Min.X},
        {AssetHivePlantWind::ScalarPositionRange, DecodeBounds.Max.X},
        {AssetHivePlantWind::ScalarDirectionMin, DecodeBounds.Min.Y},
        {AssetHivePlantWind::ScalarDirectionRange, DecodeBounds.Max.Y},
        {AssetHivePlantWind::ScalarWeightMin, DecodeBounds.Min.Z},
        {AssetHivePlantWind::ScalarWeightRange, DecodeBounds.Max.Z},
        {AssetHivePlantWind::ScalarUV3BoundsMode, AssetHivePlantWind::DefaultUV3BoundsMode},
        {TEXT("SharedStartHeight"), Motion.SharedStartHeight},
        {TEXT("Branch1StretchLimit"), Motion.Primary.Stretch * Scale},
        {TEXT("Branch2StretchLimit"), Motion.Secondary.Stretch * Scale},
        {TEXT("RipplePlanar"), Motion.RipplePlanar * Scale}, {TEXT("RippleDirectional"), Motion.RippleDirectional * Scale},
        {TEXT("RippleSpeed"), Motion.RippleSpeed}, {TEXT("RippleIndependence"), Motion.RippleIndependence},
        {TEXT("RippleFlexibility"), 0.f}, {TEXT("RippleShimmer"), bRipple ? 0.5f : 0.f}};
    const auto AddLayer = [&](const FString &Prefix, const AssetHivePlantWind::FBranchMotion &Layer) {
      Scalars.Emplace(FName(*(Prefix + TEXT("Bend"))), Layer.Bend * Scale);
      Scalars.Emplace(FName(*(Prefix + TEXT("Speed"))), Layer.Speed);
      Scalars.Emplace(FName(*(Prefix + TEXT("Turbulence"))), Layer.Turbulence);
      Scalars.Emplace(FName(*(Prefix + TEXT("Flexibility"))), Layer.Flexibility);
      Scalars.Emplace(FName(*(Prefix + TEXT("Independence"))), Layer.Independence);
      const FName Absolute(*(Prefix + TEXT("Oscillation"))), Ratio(*(Prefix + TEXT(" Oscillation Ratio")));
      float ParentRatio = 0.f;
      const bool bUseRatio = ParentMaterial->GetScalarParameterValue(FMaterialParameterInfo(Ratio), ParentRatio);
      if (bUseRatio) {
        // Native grass imports expose the Zion parent's effective ratios. Their Game
        // Wind absolute values are inactive on this graph. Mirror the active inputs.
        const float RatioValue = WindStyle == EPlantSyntheticWind::Branch1
            ? ParentRatio : (Layer.Bend > 0.f ? Layer.Oscillation / Layer.Bend : 0.f);
        Scalars.Emplace(Ratio, RatioValue);
      } else {
        Scalars.Emplace(Absolute, Layer.Oscillation * Scale);
      }
      if (bHadPreset) {
        const FName Inactive = bUseRatio ? Absolute : Ratio;
        MaterialInstance->ScalarParameterValues.RemoveAll([&](const FScalarParameterValue &P) {
          return P.ParameterInfo == FMaterialParameterInfo(Inactive);
        });
      }
    };
    AddLayer(TEXT("Shared"), Motion.Shared);
    AddLayer(TEXT("Branch1"), Motion.Primary);
    AddLayer(TEXT("Branch2"), Motion.Secondary);
    if (bSyntheticWind) {
      for (const auto &Switch : Switches) {
        MaterialInstance->SetStaticSwitchParameterValueEditorOnly(FMaterialParameterInfo(Switch.Key), Switch.Value);
      }
      for (const auto &Scalar : Scalars) {
        MaterialInstance->SetScalarParameterValueEditorOnly(FMaterialParameterInfo(Scalar.Key), Scalar.Value);
      }
      Metadata.SetValue(MaterialInstance, WindTag, PlantSyntheticWindName(WindStyle));
    } else {
      FStaticParameterSet Overrides = MaterialInstance->GetStaticParameters();
      for (const auto &Switch : Switches) {
        if (bLegacyPreset && Switch.Key == TEXT("SharedEnable")) continue;
        Overrides.StaticSwitchParameters.RemoveAll([&](const FStaticSwitchParameter &P) {
          return P.ParameterInfo == FMaterialParameterInfo(Switch.Key);
        });
      }
      const auto RemoveScalars = [&](const auto &Owned) {
        for (const auto &Scalar : Owned) {
          MaterialInstance->ScalarParameterValues.RemoveAll([&](const FScalarParameterValue &P) {
            return P.ParameterInfo == FMaterialParameterInfo(Scalar.Key);
          });
        }
      };
      if (bLegacyPreset) RemoveScalars(LegacyScalars);
      else RemoveScalars(Scalars);
      MaterialInstance->UpdateStaticPermutation(Overrides);
      Metadata.RemoveValue(MaterialInstance, WindTag);
    }
  }

  if (bBillboard) ApplyPlantBillboardWindPolicy(MaterialInstance, bStaticBillboard);
  // Publish the complete parameter set once, after texture compilation.
  UMaterialEditingLibrary::UpdateMaterialInstance(MaterialInstance);
  MaterialInstance->MarkPackageDirty();
  FinalizeImportedAsset(MaterialInstance);
  if (bIsNew) {
    FAssetRegistryModule::AssetCreated(MaterialInstance);
  }
  AssetHiveThumbnailRefresh::Queue(MaterialInstance);
  return MaterialInstance;
}

static UMaterialInstanceConstant *
CreateDecalMaterialInstance(const FString &MaterialFolder,
                            const FString &AssetStem,
                            UTexture *DiffuseTexture, UTexture *NormalTexture,
                            UTexture *OpacityTexture, UTexture *ORMTexture,
                            UTexture *DisplacementTexture,
                            const FString &DecalParentMode) {
  UMaterialInterface *ParentMaterial = LoadDecalMaterialParent(
      {DiffuseTexture, NormalTexture, OpacityTexture, ORMTexture,
       DisplacementTexture},
      DecalParentMode);
  if (!ParentMaterial) {
    return nullptr;
  }

  const FString MaterialAssetName =
      UAssetHiveSettings::GetDecalMaterialName(AssetStem);
  const FString MaterialPackagePath = MaterialFolder / MaterialAssetName;
  UPackage *MaterialPackage = CreatePackage(*MaterialPackagePath);
  UMaterialInstanceConstant *MaterialInstance =
      FindObject<UMaterialInstanceConstant>(MaterialPackage,
                                            *MaterialAssetName);
  const bool bIsNew = MaterialInstance == nullptr;
  if (!MaterialInstance) {
    MaterialInstance = NewObject<UMaterialInstanceConstant>(
        MaterialPackage, *MaterialAssetName, RF_Public | RF_Standalone);
  }
  if (!MaterialInstance) {
    return nullptr;
  }
  MaterialInstance->SetParentEditorOnly(ParentMaterial);

  const FString OpacitySwitch =
      UAssetHiveSettings::GetDecalUseOpacityTextureSwitch();
  if (!OpacitySwitch.IsEmpty()) {
    MaterialInstance->SetStaticSwitchParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*OpacitySwitch)), true);
    UMaterialEditingLibrary::UpdateMaterialInstance(MaterialInstance);
  }

  const FString DiffuseParameter =
      UAssetHiveSettings::GetDecalDiffuseParameter();
  const FString NormalParameter =
      UAssetHiveSettings::GetDecalNormalParameter();
  const FString OpacityParameter =
      UAssetHiveSettings::GetDecalOpacityParameter();
  const FString ORMParameter =
      UAssetHiveSettings::GetDecalORMTextureParameter();
  const FString DisplacementParameter =
      UAssetHiveSettings::GetDecalDisplacementParameter();
  if (DiffuseTexture && !DiffuseParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*DiffuseParameter)), DiffuseTexture);
  }
  if (NormalTexture && !NormalParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*NormalParameter)), NormalTexture);
  }
  if (OpacityTexture && !OpacityParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*OpacityParameter)), OpacityTexture);
  }
  if (ORMTexture && !ORMParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*ORMParameter)), ORMTexture);
  }
  if (DisplacementTexture && !DisplacementParameter.IsEmpty()) {
    MaterialInstance->SetTextureParameterValueEditorOnly(
        FMaterialParameterInfo(FName(*DisplacementParameter)),
        DisplacementTexture);
  }
  UMaterialEditingLibrary::UpdateMaterialInstance(MaterialInstance);
  MaterialInstance->MarkPackageDirty();
  FinalizeImportedAsset(MaterialInstance);
  if (bIsNew) {
    FAssetRegistryModule::AssetCreated(MaterialInstance);
  }
  AssetHiveThumbnailRefresh::Queue(MaterialInstance);
  return MaterialInstance;
}

int32 UAssetHiveImportCommandlet::Main(const FString& Params) {
  // Explicit command-line jobs remain readable; editor imports never create/read job files.
  FString JobFilePath, JobContent;
  TSharedPtr<FJsonObject> Root;
  if (!FParse::Value(*Params, TEXT("Job="), JobFilePath) ||
      !FFileHelper::LoadFileToString(JobContent, *JobFilePath) ||
      !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(JobContent), Root)) {
    UE_LOG(LogTemp, Error, TEXT("Missing or invalid -Job argument."));
    return 1;
  }
  return ImportJob(Root, UAssetHiveSettings::GetImportRootPath(), {});
}

int32 UAssetHiveImportCommandlet::ImportJob(const TSharedPtr<FJsonObject>& Root,
    const FString& DestinationPath, TFunction<void(int32, const FString&, bool)> OnProgress,
    TArray<FString>* OutImportedFolders, TArray<TSharedPtr<FJsonValue>>* OutAssetResults,
    TFunction<bool(const FString&, const FString&)> ConfirmOverwrite) {
  if (OutAssetResults) OutAssetResults->Reset();
  TGuardValue<bool> ImportFailureGuard(GAssetHiveImportFailed, false);
  if (OutImportedFolders) OutImportedFolders->Reset();
  if (!Root.IsValid() || !UAssetHiveSettings::IsValidImportRootPath(DestinationPath)) {
    UE_LOG(LogTemp, Error, TEXT("Invalid import job or import root path: %s"), *DestinationPath);
    return 1;
  }
  const auto SetStageProgress = [&OnProgress](float Target, const FString& Stage, bool bShowInEditor = true) {
    const int32 Percent = FMath::Clamp(FMath::RoundToInt(Target), 0, 100);
    UE_LOG(LogTemp, Display, TEXT("[AssetHiveProgress]%d|%s"), Percent, *Stage);
    if (OnProgress) OnProgress(Percent, Stage, bShowInEditor);
  };
  SetStageProgress(2.0f, TEXT("读取导入任务"), false);
  // 2026-10-08：植被（3dplant）的 FoliageType 改为导入时自动创建（每个静态网格体
  // 一个 FT_ 资产，放在资产文件夹根）。软件侧不再下发 createFoliage 字段，
  // 只有在 job 里显式写入 false 时才关闭，方便排查/回退。
  bool bCreateFoliageDefault = true;
  Root->TryGetBoolField(TEXT("createFoliage"), bCreateFoliageDefault);

  const TArray<TSharedPtr<FJsonValue>> *AssetsJson = nullptr;
  if (!Root->TryGetArrayField(TEXT("assets"), AssetsJson) ||
      AssetsJson == nullptr || AssetsJson->IsEmpty()) {
    UE_LOG(LogTemp, Error, TEXT("No assets in job file."));
    return 1;
  }

  FAssetToolsModule &AssetToolsModule = FAssetToolsModule::GetModule();
  bool bNeedRestoreInterchange = false;
  bool bInterchangeOriginalValue = true;
#if (ENGINE_MAJOR_VERSION >= 5 && ENGINE_MINOR_VERSION >= 4)
  if (IConsoleVariable *InterchangeEnable =
          IConsoleManager::Get().FindConsoleVariable(
              TEXT("Interchange.FeatureFlags.Import.Enable"))) {
    bInterchangeOriginalValue = InterchangeEnable->GetBool();
    InterchangeEnable->Set(false);
    bNeedRestoreInterchange = true;
    UE_LOG(LogTemp, Display,
           TEXT("AssetHive import: disable Interchange for FBX import"));
  }
#endif

  struct FSharedZion3DMaterial {
    FString Signature;
    FString ParentType;
    UMaterialInstanceConstant* Instance = nullptr;
    TMap<FString, UTexture*> Textures;
  };
  // Deliberately scoped to this job: unrelated packages are never searched by
  // short material name. The first owner stores Material/Tex; later meshes
  // reference those same objects instead of importing duplicate textures.
  TMap<FString, FSharedZion3DMaterial> SharedZion3DMaterials;
  struct FZionPlantMaterialInputs {
    FString MaterialStem;
    FString InstanceFolder;
    FString ParentPath;
    UTexture *Diffuse = nullptr;
    UTexture *Normal = nullptr;
    UTexture *ORM = nullptr;
    UTexture *Opacity = nullptr;
    UTexture *Subsurface = nullptr;
    bool bOpacityInDiffuseAlpha = false;
    FString MaterialRole;
    bool bUseVT = false;
    EPlantSyntheticWind WindStyle = EPlantSyntheticWind::None;
  };
  TMap<FString, FZionPlantMaterialInputs> SharedZionPlantTextureInputs;
  TMap<FString, UMaterialInstanceConstant *> SharedZionPlantInstances;
  bool bAnyAssetFailed = false;
  bool bPrepareCommonOnFirstImport = false;
  Root->TryGetBoolField(TEXT("prepareCommonOnFirstImport"), bPrepareCommonOnFirstImport);
  bool bPreparedCommonForNewMesh = false;
  const int32 AssetCount = AssetsJson->Num();
  int32 AssetIndex = 0;
  TArray<TSharedPtr<FJsonValue>> OrderedAssets = *AssetsJson;
  AssetHiveZionPlantReuse::OrderNamedPlants(OrderedAssets);
  for (const TSharedPtr<FJsonValue> &AssetValue : OrderedAssets) {
    if (!AssetValue.IsValid() || AssetValue->Type != EJson::Object) {
      continue;
    }
    const int32 AssetBaseProgress =
        10 + (AssetIndex * 80) / FMath::Max(1, AssetCount);
    const int32 AssetEndProgress =
        10 + ((AssetIndex + 1) * 80) / FMath::Max(1, AssetCount);
    SetStageProgress(
        static_cast<float>(AssetBaseProgress),
        FString::Printf(TEXT("处理资产 %d/%d"), AssetIndex + 1, AssetCount), false);

    TSharedPtr<FJsonObject> AssetObject = AssetValue->AsObject();
    FString AssetName = TEXT("AssetHiveAsset");
    FString AssetId = TEXT("");
    AssetObject->TryGetStringField(TEXT("name"), AssetName);
    AssetObject->TryGetStringField(TEXT("id"), AssetId);
    const FString ResultId = AssetId;
    FString FailureMessage, SkipMessage;
    TGuardValue<bool> AssetFailureGuard(GAssetHiveImportFailed, false);
    ON_SCOPE_EXIT {
      ++AssetIndex;
      bAnyAssetFailed |= GAssetHiveImportFailed;
      if (OutAssetResults) {
        auto Item = MakeShared<FJsonObject>();
        Item->SetStringField(TEXT("assetId"), ResultId);
        Item->SetStringField(TEXT("status"), SkipMessage.IsEmpty()
            ? (GAssetHiveImportFailed ? TEXT("failed") : TEXT("success")) : TEXT("skipped"));
        const FString& Message = SkipMessage.IsEmpty() ? FailureMessage : SkipMessage;
        if (!Message.IsEmpty()) Item->SetStringField(TEXT("message"), Message);
        OutAssetResults->Add(MakeShared<FJsonValueObject>(Item));
      }
    };
    FString AssetType = TEXT("");
    AssetObject->TryGetStringField(TEXT("assetType"), AssetType);
    FString PlantAssetType;
    AssetObject->TryGetStringField(TEXT("plantAssetType"), PlantAssetType);
    if (PlantAssetType == TEXT("naniteFoliage")) {
      if (AssetType != TEXT("3dplant")) { GAssetHiveImportFailed = true; FailureMessage = TEXT("Nanite Foliage 仅适用于 3D Plants"); continue; }
      const FString Folder = ResolveNaniteFoliageFolder(
          AssetObject, FString(UAssetHiveSettings::EnvironmentImportRootPath) / TEXT("Vegetation"), FailureMessage);
      if (Folder.IsEmpty()) { GAssetHiveImportFailed = true; continue; }
      const auto Result = ZionAssetHiveNaniteImport::Run(AssetObject.ToSharedRef(), Folder);
      if (Result->TryGetStringField(TEXT("error"), FailureMessage) && !FailureMessage.IsEmpty()) GAssetHiveImportFailed = true;
      else if (OutImportedFolders) OutImportedFolders->AddUnique(Folder);
      continue;
    }

    FString CategoryFolder = TEXT("Others");
    AssetObject->TryGetStringField(TEXT("categoryFolder"), CategoryFolder);
    FString AssetFolderName = TEXT("");
    AssetObject->TryGetStringField(TEXT("assetFolderName"), AssetFolderName);
    // 裁切变体的面数预设：App 侧「面数预设」随导入 job 下发（metadata 的
    // foliageOpaque.faceBudget）。> 0 时覆盖植被档位表的 _OPAQUE 面数上限；
    // 0 / 未下发 = 沿用档位表（Grass 15 万 / Bush 30 万）。
    // 没有这条通路时，界面上改面数对 UE 侧完全无效 —— 生成的 FBX 是全密度，
    // 而 Nanite 保留百分比仍按档位表算，看起来就是"改了面数还是 15 万"。
    int32 OpaqueFaceBudgetOverride = 0;
    {
      double OpaqueFaceBudgetRaw = 0.0;
      if (AssetObject->TryGetNumberField(TEXT("opaqueFaceBudget"), OpaqueFaceBudgetRaw)
          && OpaqueFaceBudgetRaw > 0.0) {
        OpaqueFaceBudgetOverride =
            static_cast<int32>(FMath::Clamp(OpaqueFaceBudgetRaw, 1.0, 5000000.0));
      }
    }
    AssetType = AssetType.TrimStartAndEnd().ToLower();
    if (AssetType == TEXT("atlases")) AssetType = TEXT("atlas");
    bool bCreateFoliageForAsset = false;
    const bool bHasCreateFoliageOverride = AssetObject->TryGetBoolField(
        TEXT("createFoliage"), bCreateFoliageForAsset);
    if (!bHasCreateFoliageOverride) {
      bCreateFoliageForAsset = bCreateFoliageDefault;
    }
    const bool bIsAtlas = AssetType == TEXT("atlas");
    const bool bIsSurface = AssetType == TEXT("surface");
	const bool bSurface3DMaterial = IsSurface3DMaterial(AssetObject);
	const FString SurfaceResolution = bIsSurface ? ResolveSurfaceResolution(AssetObject, Root) : FString();
    const bool bIsDecal = AssetType == TEXT("decal");
    const bool bIsHdri = AssetType == TEXT("hdri");
    const bool bIsModelAsset =
        AssetType == TEXT("3d") || AssetType == TEXT("3dplant");
    FString MeshOverwritePolicy;
    FAssetHiveDependencyPolicy Dependencies;
    TArray<FString> OverwriteTargets;
    if (bIsModelAsset && AssetObject->TryGetStringArrayField(TEXT("meshOverwritePolicy"), OverwriteTargets)) {
      Dependencies.bOverwriteMeshes = OverwriteTargets.Contains(TEXT("mesh"));
      Dependencies.bOverwriteMaterials = OverwriteTargets.Contains(TEXT("material"));
      Dependencies.bOverwriteTextures = OverwriteTargets.Contains(TEXT("texture"));
      Dependencies.bSelective = !(Dependencies.bOverwriteMeshes && Dependencies.bOverwriteMaterials && Dependencies.bOverwriteTextures);
    } else {
      AssetObject->TryGetStringField(TEXT("meshOverwritePolicy"), MeshOverwritePolicy);
      Dependencies.bSelective = bIsModelAsset && MeshOverwritePolicy == TEXT("meshOnly");
    }
    FString FirstImportError;
    if (Dependencies.bSelective) AssetObject->TryGetStringField(TEXT("firstImportError"), FirstImportError);
    bool bSkippedNewMeshes = false;
    FAssetHiveMeshStaging Staging;
    const bool bIs3DAsset = AssetType == TEXT("3d");
    const bool bUsesObjectMaterial = bIs3DAsset || bIsAtlas;
    const bool bHasLibraryId = !AssetId.TrimStartAndEnd().IsEmpty();
    if (!bHasLibraryId) {
      AssetId = TEXT("UnknownId");
    }
    FEnvironmentAssetProfile EnvironmentProfile;
		if (bSurface3DMaterial) EnvironmentProfile = ResolveEnvironmentAssetProfile({});
    FPlantAssetProfile PlantProfile;
    bool bNaniteMasked = false;
    if (AssetType == TEXT("3dplant")) AssetObject->TryGetBoolField(TEXT("naniteMasked"), bNaniteMasked);
    FString PlantExportMode;
    if (AssetType == TEXT("3dplant")) AssetObject->TryGetStringField(TEXT("plantExportMode"), PlantExportMode);
    TArray<FString> AssetStandardTags;
    // 所有 Asset Type 都收标签：第三方目录判定对 Surface / Decal 同样生效，而这两类的
    // job 只有 tags、没有 standardAssetTags。
    CollectAssetTags(AssetObject, AssetStandardTags);
    if (bIsAtlas) AssetStandardTags.AddUnique(TEXT("ThirdParty"));
    // 分类用的标签集合（标准 Asset Tag 优先，缺失时回落到合并 tags）。3D 资产的分类
    // 与减面档位都基于这一份，避免两处口径漂移。
    TArray<FString> EnvironmentProfileTags;
    CollectEnvironmentProfileTags(AssetObject, AssetStandardTags,
                                  EnvironmentProfileTags);
    AddThirdPartyMarkerIfNeeded(AssetStandardTags, EnvironmentProfileTags);
    // 第三方目录判定（2026-10-27）：3D Assets / 3D Plants / Surface / Decal 都在原本导出
    // 路径末尾追加 ThirdParty（Objects/ThirdParty、Vegetation/Grass/ThirdParty、
    // TilableTex/ThirdParty、Decal/ThirdParty）。HDRI 不追加：它没有标准 Asset Tag，
    // 导出结构与来源无关。
    // 判定用合并标签：标准 Asset Tag 的 ThirdParty，以及 tags 里仍保留的
    // Megascans / PBRMAX 来源标记（见 IsThirdPartyAsset）；Surface / Decal 的 job 只有
    // tags、没有 standardAssetTags。
    const bool bThirdPartyFolder =
        (bUsesObjectMaterial || AssetType == TEXT("3dplant") || bIsSurface || bIsDecal) &&
        IsThirdPartyAsset(AssetStandardTags);
    if (bUsesObjectMaterial) {
      // 第三方 Props（2026-10-28）：来源标记只写在 tags 里（Megascans / PBRMAX）而标准标签
      // 只有 Props 时，也给分类补 ThirdParty 标记，让"第三方 Props 走 Objects 档"对旧载荷生效。
      // （标记已在上面统一补齐，这里保留注释说明来源。）

      // 命名沿用旧规则（2026-10-27）：ThirdParty 只是目录层，不进对象名；Megascans 来源
      // 的 3D 资产仍按"只用资产 ID"命名（见 ApplyThirdPartyLegacyNaming）。
      EnvironmentProfile = ApplyThirdPartyLegacyNaming(
          ResolveEnvironmentAssetProfile(EnvironmentProfileTags),
          AssetStandardTags);
			FString TextureGroupMode;
			AssetObject->TryGetStringField(TEXT("textureGroupMode"), TextureGroupMode);
			if (AssetType == TEXT("3d") && TextureGroupMode == TEXT("channel")) {
				ApplyMaskMaterialMode(EnvironmentProfile);
			}
      // 导出侧的 categoryFolder 只承载"基础分类目录"。Zion 资产刻意传空串，
      // 由这里按 Asset Tag 推导（ThirdParty/Dressing → Objects、Kits → Kit、
      // Props → Props、Destructible → Destructible），保持这份映射
      // 只有一处权威定义；非 Zion 资产仍由导出侧给出分类。
      // 用户选定的二级目录走独立的 zionSubfolder 字段，在下面单独拼接。
      if (bIsAtlas || CategoryFolder.TrimStartAndEnd().IsEmpty() ||
          (EnvironmentProfile.FolderName == TEXT("Kit") && CategoryFolder.Equals(TEXT("Kits"), ESearchCase::IgnoreCase))) {
        CategoryFolder = EnvironmentProfile.FolderName;
      }
      // 迁移期兜底：第三方资产若来自不带标准标签的老 job / 老库，导出侧仍会给出按类型
      // 推导的 "3D_Assets"。这类资产应落 Objects（再由 ThirdParty 层细分），不能因为
      // 导出侧给了泛化目录就留在 3D_Assets 下。
      if (bThirdPartyFolder &&
          CategoryFolder.Equals(TEXT("3D_Assets"), ESearchCase::IgnoreCase)) {
        CategoryFolder = EnvironmentProfile.FolderName;
      }
    } else if (AssetType == TEXT("3dplant")) {
      // 3D Plants（md §5.2）：按库分类落到 Vegetation/<子类>/。
      // 库分类（job 的 plantCategory，来自元数据 category 字段）先于 tag 判断：
      // Megascans 植被的 standardAssetTags 通常只有 "Megascans"，分档信息只在
      // category 里（Shrub / Grass / Fern …），靠 tag 会全部落到默认分支。
      FString PlantCategory;
      AssetObject->TryGetStringField(TEXT("plantCategory"), PlantCategory);
      TArray<FString> ProfileTags = EnvironmentProfileTags;
      const bool bThirdPartyProfile = IsThirdPartyAsset(AssetStandardTags);
      FString SyntheticWindMode;
      if (bThirdPartyProfile) {
        SyntheticWindMode = ThirdPartyWindMode(AssetObject);
      } else {
        AssetObject->TryGetStringField(TEXT("plantSyntheticWind"), SyntheticWindMode);
      }
      // Search tags are free text; keep only provenance from them when a standard tag list exists.
      if (HasAssetTag(AssetStandardTags, TEXT("Megascans"))) ProfileTags.AddUnique(TEXT("Megascans"));
      PlantProfile = ResolveJobPlantProfile(ProfileTags, PlantCategory, SyntheticWindMode);
      if (bNaniteMasked) PlantProfile.bNanite = true;
      // 显式 FBX LOD 模式使用常规 LOD 渲染，确保远端能切换到独立的 Billboard。
      // st9 保留原导入策略；历史未声明模式的载荷也不改变 Nanite 默认值。
      if (PlantProfile.SubtypeFolder != TEXT("Micro") && !bNaniteMasked && PlantExportMode.Equals(TEXT("lod"), ESearchCase::IgnoreCase) &&
          AssetHasFbxPlantModels(AssetObject)) {
        PlantProfile.bNanite = false;
      }
      // 合成 SpeedTree 风由导入时选择（grass / bush / fern / auto / 不选），随 job 传入：未选择时
      // 不写风动 UV、也不切换 ST 风母材质；选择后写入的即导出到引擎的那个网格
      // （勾选不透明剪切并导出裁切版本时，裁切资产同样处理）。
      // "auto" = 预设分类 v3：不覆盖，保留 ResolvePlantAssetProfile 按库类别给出的预设
      // （蕨类/草本类 → Fern，灌木 → Bush，草类 → Grass），并把最终选择打进导入日志，
      // 便于美术按资产核对，无需逐个人工挑选。
      SyntheticWindMode.TrimStartAndEndInline();
      SyntheticWindMode = SyntheticWindMode.ToLower();
      if (PlantProfile.SubtypeFolder == TEXT("Micro") || !AssetHasFbxPlantModels(AssetObject)) {
        PlantProfile.SyntheticWind = EPlantSyntheticWind::None;
      } else if (SyntheticWindMode == TEXT("grass")) {
        PlantProfile.SyntheticWind = EPlantSyntheticWind::Branch1;
      } else if (SyntheticWindMode == TEXT("bush")) {
        PlantProfile.SyntheticWind = EPlantSyntheticWind::Branch1Branch2UV3;
      } else if (SyntheticWindMode == TEXT("fern")) {
        PlantProfile.SyntheticWind = EPlantSyntheticWind::Fern;
      } else if (SyntheticWindMode == TEXT("herb")) {
        PlantProfile.SyntheticWind = EPlantSyntheticWind::Herb;
      } else if (SyntheticWindMode == TEXT("groundcover")) {
        PlantProfile.SyntheticWind = EPlantSyntheticWind::GroundCover;
      } else if (SyntheticWindMode == TEXT("tree")) {
        PlantProfile.SyntheticWind = EPlantSyntheticWind::Tree;
      } else if (SyntheticWindMode == TEXT("palm")) {
        PlantProfile.SyntheticWind = EPlantSyntheticWind::Palm;
      } else if (SyntheticWindMode == TEXT("auto")) {
        UE_LOG(LogTemp, Log,
               TEXT("AssetHive import: 合成风预设=自动 → %s（库类别 \"%s\"）"),
               PlantSyntheticWindName(PlantProfile.SyntheticWind), *PlantCategory);
      } else {
        PlantProfile.SyntheticWind = EPlantSyntheticWind::None;
      }
      CategoryFolder = PlantProfile.SubtypeFolder;
    }
    // 减面档位（2026-10-29 定稿，与 tag 规则对齐）：
    //   - 3D Assets 里**第三方 asset tag 统一走 Dressing 档**（ThirdParty 标准标签或
    //     Megascans / PBRMAX 来源标记），即使同时带 Props/Kits/MEGA/Destructible；
    //   - 只有**非第三方**资产才按 Props 15 万 / Kits、MEGA、Destructible 各 10 万分档；
    //   - 取不到固定档的一律 Dressing 兜底（单边 ≥5m 55 万、否则 30 万）。
    const bool bThirdPartyAssetTags = IsThirdPartyAsset(AssetStandardTags);
    int32 FixedTriangleBudget = 0;
    if (bIs3DAsset && !bThirdPartyAssetTags) {
      FixedTriangleBudget =
          ResolveFixedTriangleBudgetFromTags(EnvironmentProfileTags);
    }
    const bool bScanSourceAsset = ShouldApplyDressingTriangleBudget(
        bIs3DAsset, bThirdPartyAssetTags, FixedTriangleBudget);
    FString AssetDestinationPath =
        bUsesObjectMaterial ? UAssetHiveSettings::EnvironmentImportRootPath : DestinationPath;
	if (bIsHdri) {
		// HDRI 统一归入环境资产目录，不依赖客户端版本或通用导入根目录。
		AssetDestinationPath = UAssetHiveSettings::EnvironmentImportRootPath;
		CategoryFolder = TEXT("HDRI");
	}
    if (AssetType == TEXT("3dplant")) {
      // md §5.2：Content/Environment/Asset/Vegetation/<Tree|Bush|Grass|Micro|HeroFoliage>/
      AssetDestinationPath = FString(UAssetHiveSettings::EnvironmentImportRootPath) / TEXT("Vegetation");
    }
    FString SurfaceExportRootPath;
    if ((bIsSurface || bIsDecal) && AssetObject->TryGetStringField(TEXT("exportRootPath"),
                                                     SurfaceExportRootPath) &&
        UAssetHiveSettings::IsValidImportRootPath(SurfaceExportRootPath)) {
      AssetDestinationPath = SurfaceExportRootPath;
    }
    const FString SafeAssetName = MakeSafeObjectName(AssetName);
    const FString SafeAssetId = MakeSafeObjectName(AssetId);
    const FString SafeCategoryFolder = MakeSafeObjectName(CategoryFolder);
    // Zion 资产（库元数据 zionTags 非空）走单独导出约定：资产文件夹不带 _<id> 后缀，
    // 且材质实例 / 纹理 / 静态网格体各进独立子目录。第三方资产维持原有命名，
    // 避免与已导入的同名资产互相覆盖。
    // Zion 资产判定（2026-10-29 定稿）：
    //   - **显式 Zion**（zionTags 非空）→ 落 <分类>/<zionSubfolder>/，按 Zion 约定导出；
    //   - **Temp**（带 Temp 标记）是 Zion 的**变体**：导出规格跟随 Zion（无 _<id> 后缀、
    //     Material/Tex/Mesh 子目录），在本分类下使用 Temp_ 开头的资产目录。
    // 两者都不追加 ThirdParty 层（Temp 也不叠第三方层）。
    const bool bExplicitZionAsset = !bIsAtlas && HasZionTaggedAsset(AssetObject);
    const bool bMicroPlant = AssetType == TEXT("3dplant") && PlantProfile.SubtypeFolder == TEXT("Micro");
    const FString ZionPlantParentMaterialPath = bMicroPlant
        ? TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_Micro_ST_VT.MI_Env_Micro_ST_VT")
        : ResolveZionPlantParentMaterialPath(AssetType, AssetObject);
    if (!ZionPlantParentMaterialPath.IsEmpty()) {
      UE_LOG(LogTemp, Log, TEXT("AssetHive import: Zion 植被默认父材质: %s"),
             *ZionPlantParentMaterialPath);
    }
    const bool bTempAsset = !bIsAtlas && HasAssetTag(AssetStandardTags, TEXT("Temp"));
    if (bTempAsset) PlantProfile.bNanite = false;
    const bool bIsZionAsset = bExplicitZionAsset || bTempAsset;
    const bool bThirdPartyPlant = AssetType == TEXT("3dplant") && !bIsZionAsset;
    if (bThirdPartyPlant && !bHasLibraryId) {
      GAssetHiveImportFailed = true;
      UE_LOG(LogTemp, Error, TEXT("AssetHive: third-party plant '%s' has no library ID"), *AssetName);
      continue;
    }
    const auto WindOriginals = GetZionWindObject(AssetObject,TEXT("plantWindOriginals"));
    const auto LayerSource=GetZionWindObject(AssetObject,TEXT("plantWindLayers"));
    TSharedPtr<FJsonObject> LayerVariants, LayerSources;
    FPlantBranch2Bounds DecodeBounds;
    FString LayerDirectory;
    if (LayerSource) {
      FString LayerFile, Text;
      TSharedPtr<FJsonObject> Manifest;
      if (LayerSource->TryGetStringField(TEXT("file"),LayerFile) && FFileHelper::LoadFileToString(Text,*LayerFile) &&
          FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text),Manifest) && Manifest.IsValid()) {
        double Version=0;
        if (Manifest->TryGetNumberField(TEXT("schemaVersion"),Version) && Version==1)
          LayerVariants=GetZionWindObject(Manifest,TEXT("variants"));
      }
      LayerSources=GetZionWindObject(LayerSource,TEXT("sourceByVariant"));
      if (!LayerVariants || !LayerSources) {
        UE_LOG(LogTemp,Error,TEXT("Invalid plant hierarchy: %s"),*LayerFile); GAssetHiveImportFailed=true; continue;
      }
      DecodeBounds = GetPlantBranch2Bounds(*LayerVariants);
      LayerDirectory = FPaths::GetPath(LayerFile);
    }
    const auto NativePlantWind = GetZionWindObject(AssetObject, TEXT("nativePlantWind"));
    const bool bHasZionNativeWind = AssetType == TEXT("3dplant") && bIsZionAsset && !bMicroPlant &&
        HasZionNativeWindParameters(NativePlantWind);
    if (bHasZionNativeWind) {
      // 原生风使用源 UV 与 JSON 参数，不允许导出面板的合成风重写其编码。
      PlantProfile.SyntheticWind = EPlantSyntheticWind::None;
    }
    // Env_ 与 Temp_ 都属"前缀层"，不参与名字本身：先把资产名里已有的这两个前缀
    // 按任意叠加顺序全部剥掉，再由下面的规则统一加回（Temp 由 bTemp 决定，
    // Env_ 在对象名前缀处补）。否则 "Env_Temp_stone_rubble_pile" 这类源名
    // 会叠成 Temp_Env_Temp_...。
    // Zion 资产另有约定：落在 <分类>/<用户选定二级目录>/ 下，分类信息由上级目录表达，
    // 名字同样不带 Env_（Env_diaodeng -> diaodeng）。
    FString FolderStemSource = MakeSafeObjectName(SafeAssetName);
    for (int32 Guard = 0; Guard < 8; ++Guard) {
      if (FolderStemSource.StartsWith(TEXT("Temp_"), ESearchCase::IgnoreCase)) {
        FolderStemSource = FolderStemSource.RightChop(5).TrimStartAndEnd();
        continue;
      }
      const FString Stripped = StripEnvironmentNamePrefix(FolderStemSource);
      if (!Stripped.Equals(FolderStemSource, ESearchCase::CaseSensitive)) {
        FolderStemSource = Stripped.TrimStartAndEnd();
        continue;
      }
      break;
    }
    FString SafeAssetFolderName = MakeSafeObjectName(
        AssetFolderName.IsEmpty() ? FolderStemSource : AssetFolderName);
    const bool bZionPlant = AssetType == TEXT("3dplant") && bIsZionAsset;
    if (bZionPlant && bHasLibraryId) {
      // 旧发送端可能在显式 Zion 标签与供应商标签共存时已给目录追加库 ID。
      SafeAssetFolderName.RemoveFromEnd(TEXT("_") + SafeAssetId, ESearchCase::IgnoreCase);
    }
    // Keep the on-disk asset folder aligned with every other exported object:
    // the internal asset ID is part of the folder name as well.
    // Zion 资产例外：不带 ID 后缀（由用户选定的二级目录承担归类职责）。
    if (!bIsZionAsset && !SafeAssetId.IsEmpty() &&
        !SafeAssetFolderName.EndsWith(
            FString::Printf(TEXT("_%s"), *SafeAssetId),
            ESearchCase::IgnoreCase)) {
      SafeAssetFolderName += TEXT("_") + SafeAssetId;
    }
    // Temp 标记（临时/草稿资产）在文件夹名上再加一层前缀，便于整批识别与清理。
    // Temp 优先于 Zion：两者共存时仍保留 Zion 的"无 ID 后缀 / 去 Env_ 前缀"规则，
    // 只额外叠加 Temp_ 前缀。
    if (bTempAsset && !SafeAssetFolderName.IsEmpty() &&
        !SafeAssetFolderName.StartsWith(TEXT("Temp_"), ESearchCase::IgnoreCase)) {
      SafeAssetFolderName = TEXT("Temp_") + SafeAssetFolderName;
    }
    const FString AssetStem =
        AssetType == TEXT("3dplant") && bIsZionAsset
            ? SafeAssetFolderName
            : FString::Printf(TEXT("%s_%s"), *SafeAssetName, *SafeAssetId);
    FString PlantObjectIdentifier = (bZionPlant ? SafeAssetFolderName : SafeAssetId).TrimStartAndEnd();
    const bool bFbxPlantModels = AssetType == TEXT("3dplant") && AssetHasFbxPlantModels(AssetObject);
    const bool bOpaquePlantSet = bFbxPlantModels && IsOpaquePlantModelSet(AssetObject);
    // 第三方的两种表示放在同一 Name_ID 资产目录下。
    const FString PlantFolderName = BuildPlantRepresentationFolder(
        SafeAssetFolderName, bThirdPartyPlant, bOpaquePlantSet);
    // 对象名词干直接复用资产文件夹名：Zion 的"去 Env_ / 不带 ID"与 Temp 的
    // "Temp_ 前缀"只在文件夹名这一处计算，SM_/T_/MI_ 与文件夹因此天然一致，
    // 不会出现 ID 重复或 "__"。
    FString EnvironmentStem =
        bUsesObjectMaterial ? BuildEnvironmentObjectStem(EnvironmentProfile, AssetName,
                                                AssetId, SafeAssetFolderName)
                   : FString();
    // Zion 资产的二级目录：基础分类目录之后、资产文件夹之前的那一层。
    // 导出侧只负责给出用户填写的原始值，基础分类目录由本文件按 Asset Tag 推导
    // （见 ResolveEnvironmentAssetProfile），保持这份映射只有一处权威定义。
    // 空值表示不加这一层，资产文件夹直接落在基础分类目录下。
    FString ZionSubfolder;
    if (bIsZionAsset) {
      FString RawZionSubfolder;
      if (AssetObject->TryGetStringField(TEXT("zionSubfolder"), RawZionSubfolder)) {
        ZionSubfolder = SanitizeZionSubfolder(RawZionSubfolder);
      }
    }
    FString ZionCategoryFolder = SafeCategoryFolder;
    // 新导出不插入 Temp 层。下方仅在重导已存在的旧包时检查原目录。
    if (bExplicitZionAsset && !ZionSubfolder.IsEmpty()) {
      ZionCategoryFolder = ZionCategoryFolder.IsEmpty()
                               ? ZionSubfolder
                               : ZionCategoryFolder / ZionSubfolder;
    }
    ZionCategoryFolder = ResolveThirdPartyCategoryFolder(
        ZionCategoryFolder, bThirdPartyFolder, bIsZionAsset, bTempAsset);
    const auto FolderFor = [&](const FString &Category) {
      FString Path = AssetDestinationPath / Category / PlantFolderName;
      if (bIsSurface) {
        if (bSurface3DMaterial) Path /= TEXT("3DAssets");
        Path /= SurfaceResolution;
      }
      return Path;
    };
    FString AssetFolder = FolderFor(ZionCategoryFolder);
    const bool bNature = bIs3DAsset && SafeCategoryFolder.Equals(TEXT("Nature"), ESearchCase::IgnoreCase);
    const bool bKit = bIs3DAsset && SafeCategoryFolder.Equals(TEXT("Kit"), ESearchCase::IgnoreCase);
    if ((bTempAsset || bNature || bKit) && !HasEnvironmentExport(AssetFolder, FString())) {
      TArray<FString> Previous;
      if (bTempAsset) Previous.Add(ResolveTempCategoryFolder(ZionCategoryFolder, true, false));
      if (bNature || bKit) {
        FString OldCategory = bNature ? TEXT("Objects") : TEXT("Kits");
        if (bExplicitZionAsset && !ZionSubfolder.IsEmpty()) OldCategory /= ZionSubfolder;
        Previous.Add(ResolveTempCategoryFolder(OldCategory, bTempAsset, false));
      }
      for (const FString &Candidate : Previous) {
        const FString Old = FolderFor(Candidate);
        const bool bMatchingExport = bUsesObjectMaterial
            ? HasEnvironmentExport(Old, LegacyEnvironmentStem(EnvironmentProfile, AssetName, AssetId, SafeAssetFolderName)) ||
              HasEnvironmentExport(Old, EnvironmentStem)
            : HasEnvironmentExport(Old, FString());
        if (bMatchingExport) {
          AssetFolder = Old;
          break;
        }
      }
    }
    if (bUsesObjectMaterial) {
      const FString Legacy = LegacyEnvironmentStem(EnvironmentProfile, AssetName, AssetId, SafeAssetFolderName);
      if (Legacy != EnvironmentStem && HasEnvironmentExport(AssetFolder, Legacy) &&
          !HasEnvironmentExport(AssetFolder, EnvironmentStem)) {
        EnvironmentStem = Legacy;
      }
    }
    if (bTempAsset && bZionPlant && AssetFolder == FolderFor(ZionCategoryFolder)) {
      PlantObjectIdentifier.RemoveFromStart(TEXT("Temp_"), ESearchCase::IgnoreCase);
      if (!PlantObjectIdentifier.EndsWith(TEXT("_Temp"))) PlantObjectIdentifier += TEXT("_Temp");
    }
    // 产物子目录（2026-10-27 修订）：Surface / Decal 的材质实例与纹理默认都直接放在资产
    // 文件夹下，不再分 MI / Tex 子目录；带 Zion 标签的 Surface / Decal 例外（job 字段
    // materialFolders），仍按 MI / Tex 分目录。植被仍按 MI / Tex / Meshes 分目录，
    // Zion 3D 资产仍按 Material / Tex / Mesh 分目录。
    bool bZionMaterialFolders = false;
    if (bIsSurface || bIsDecal) {
      AssetObject->TryGetBoolField(TEXT("materialFolders"),
                                   bZionMaterialFolders);
    }
    // 植被（3dplant）：材质实例 / 纹理 / 静态网格体分目录存放，FoliageType 留在资产文件夹根。
    const bool bUsesFoliageFolders = AssetType == TEXT("3dplant");
    // Zion 3D 资产：三类产物同样分目录，目录名按项目约定为 Material / Tex / Mesh。
    const bool bUsesZionFolders = bIs3DAsset && bIsZionAsset;
    // Zion 标签的 Surface / Decal：沿用 MI / Tex 两级子目录。
    const bool bUsesZionMaterialFolders =
        (bIsSurface || bIsDecal) && bZionMaterialFolders;
    const FString TextureFolder =
        (bUsesFoliageFolders || bUsesZionFolders || bUsesZionMaterialFolders)
            ? AssetFolder / TEXT("Tex")
            : AssetFolder;
    const FString MaterialFolder =
        bUsesZionFolders ? AssetFolder / TEXT("Material")
                         : ((bUsesFoliageFolders || bUsesZionMaterialFolders)
                                ? AssetFolder / TEXT("MI")
                                : AssetFolder);
    const FString MeshFolder =
        bUsesZionFolders ? AssetFolder / TEXT("Mesh")
                         : (bUsesFoliageFolders ? AssetFolder / TEXT("Meshes")
                                                : AssetFolder);
    if (ConfirmOverwrite && (!Dependencies.bSelective || Dependencies.bOverwriteMeshes || Dependencies.UpdatesDependencies())) {
      IAssetRegistry& Registry = FAssetRegistryModule::GetRegistry();
      if (IFileManager::Get().DirectoryExists(*FPackageName::LongPackageNameToFilename(AssetFolder))) {
        Registry.ScanPathsSynchronous({AssetFolder});
      }
      // Query the actual output folders so a sibling or nested representation does not trigger confirmation.
      FARFilter Filter;
      Filter.PackagePaths = {FName(*AssetFolder)};
      Filter.PackagePaths.AddUnique(FName(*TextureFolder));
      Filter.PackagePaths.AddUnique(FName(*MaterialFolder));
      Filter.PackagePaths.AddUnique(FName(*MeshFolder));
      TArray<FAssetData> ExistingAssets;
      Registry.GetAssets(Filter, ExistingAssets);
      if (!ExistingAssets.IsEmpty() && !ConfirmOverwrite(AssetName, AssetFolder)) {
        SkipMessage = TEXT("已跳过覆盖");
        continue;
      }
    }
    const bool bUseVT = IsAssetVirtualTextureImportEnabled();
    FString MaterialMatching;
    AssetObject->TryGetStringField(TEXT("materialMatching"), MaterialMatching);
    const bool bNamedZion3D = bIs3DAsset && bIsZionAsset && MaterialMatching == TEXT("name");
    const bool bNamedZionPlant = AssetType == TEXT("3dplant") && bIsZionAsset && MaterialMatching == TEXT("name");
    const bool bNamedZionMaterial = bNamedZion3D || bNamedZionPlant;
    const FString NamedParentType = bNamedZionPlant
        ? TEXT("3dplant|") + PlantProfile.SubtypeFolder + (bUseVT ? TEXT("|vt") : TEXT("|regular"))
        : (EnvironmentProfile.bMask ? TEXT("channel|") : TEXT("texture|")) + EnvironmentProfile.TypeKey;
    const TArray<TSharedPtr<FJsonValue>>* SharedGroups = nullptr;
    if (bNamedZionMaterial && Root->TryGetArrayField(TEXT("namedMaterialGroups"), SharedGroups)) {
      FString Scope;
      AssetObject->TryGetStringField(TEXT("materialScope"), Scope);
      TArray<TSharedPtr<FJsonValue>> Groups, Slots, Files;
      for (const auto& Value : *SharedGroups) {
        if (!Value.IsValid() || Value->Type != EJson::Object || Scope.IsEmpty()) continue;
        const auto Group = Value->AsObject();
        FString GroupScope;
        if (!Group->TryGetStringField(TEXT("scope"), GroupScope) || GroupScope != Scope) continue;
        Groups.Add(Value);
        const TArray<TSharedPtr<FJsonValue>>* Textures = nullptr;
        if (!Group->TryGetArrayField(TEXT("textureSlots"), Textures)) continue;
        for (const auto& Texture : *Textures) {
          if (!Texture.IsValid() || Texture->Type != EJson::Object) continue;
          FString File;
          if (!Texture->AsObject()->TryGetStringField(TEXT("file"), File)) continue;
          Slots.Add(Texture);
          Files.Add(MakeShared<FJsonValueString>(File));
        }
      }
      // The per-job catalog is the authority, including for a texture-less
      // model placed before its shared texture owner in the batch.
      AssetObject = MakeShared<FJsonObject>(*AssetObject);
      AssetObject->SetArrayField(TEXT("materialGroups"), Groups);
      AssetObject->SetArrayField(TEXT("textureSlots"), Slots);
      AssetObject->SetArrayField(TEXT("textureFiles"), Files);
    }
    double SurfaceBaseTiling = 1.0;
    FString DecalParentMode = TEXT("decal");
    const TSharedPtr<FJsonObject> *MaterialParams = nullptr;
    if (AssetObject->TryGetObjectField(TEXT("materialParams"), MaterialParams) &&
        MaterialParams && MaterialParams->IsValid()) {
      double ParsedBaseTiling = 1.0;
      if ((*MaterialParams)->TryGetNumberField(TEXT("baseTiling"), ParsedBaseTiling) &&
          FMath::IsFinite(ParsedBaseTiling) && ParsedBaseTiling > 0.0) {
        SurfaceBaseTiling = ParsedBaseTiling;
      }
      FString ParsedDecalParentMode;
      if ((*MaterialParams)->TryGetStringField(TEXT("decalParentType"),
                                               ParsedDecalParentMode)) {
        DecalParentMode =
            UAssetHiveSettings::NormalizeDecalParentMode(ParsedDecalParentMode);
      }
    }

    TMap<int32, TMap<FString, FString>> SourceTextureSlotMapByGroup;
    TMap<int32, TMap<FString, FString>> SourceTextureBySlotByGroup;
    TMap<int32, TMap<FString, FString>> SourceTextureNormalFormatMapByGroup;
    TMap<int32, FString> SourceTextureMaterialRoleByGroup;
    TSet<int32> DiffuseAlphaGroups;
    TMap<FString, int32> SourceTextureGroupByPath;
    TMap<FString, FString> SourceTextureObjectNameByPath;
    TMap<FString, FString> SourceTextureResolutionByPath;
    const TArray<TSharedPtr<FJsonValue>> *TextureSlots = nullptr;
    if (AssetObject->TryGetArrayField(TEXT("textureSlots"), TextureSlots) &&
        TextureSlots != nullptr) {
      for (const TSharedPtr<FJsonValue> &SlotValue : *TextureSlots) {
        if (!SlotValue.IsValid() || SlotValue->Type != EJson::Object) {
          continue;
        }
        const TSharedPtr<FJsonObject> SlotObject = SlotValue->AsObject();
        if (!SlotObject.IsValid()) {
          continue;
        }
        FString SourceFile;
        FString SlotName;
        FString NormalMapFormat;
        FString ObjectName;
        FString Resolution;
        FString MaterialRole;
        int32 GroupId = 1;
        double GroupIdValue = 1.0;
        SlotObject->TryGetStringField(TEXT("file"), SourceFile);
        SlotObject->TryGetStringField(TEXT("slot"), SlotName);
        SlotObject->TryGetStringField(TEXT("objectName"), ObjectName);
        SlotObject->TryGetStringField(TEXT("resolution"), Resolution);
        SlotObject->TryGetStringField(TEXT("materialRole"), MaterialRole);
        if (SlotObject->TryGetNumberField(TEXT("groupId"), GroupIdValue)) {
          GroupId = FMath::Max(1, static_cast<int32>(GroupIdValue));
        }
        if (!SourceFile.IsEmpty() && !SlotName.IsEmpty()) {
          GroupId = FMath::Max(1, GroupId);
          const FString SourceKey = NormalizePathLower(SourceFile);
          FString NormalizedSlotName = SlotName.ToLower();
          // Decal 基础色（2026-11-03）：导出侧按源叫法给 _D（Diffuse/BaseColor）或 _AL（Albedo），
          // 两种叫法都必须归一成 albedo，否则从 Albedo 源来的贴花会丢 diffuse。
          if (bIsDecal && (NormalizedSlotName == TEXT("d") ||
                           NormalizedSlotName == TEXT("al") ||
                           NormalizedSlotName == TEXT("bc") ||
                           NormalizedSlotName == TEXT("diffuse") ||
                           NormalizedSlotName == TEXT("albedo") ||
                           NormalizedSlotName == TEXT("basecolor"))) {
            NormalizedSlotName = TEXT("albedo");
          } else if (bIsDecal && (NormalizedSlotName == TEXT("n") ||
                                  NormalizedSlotName == TEXT("normal"))) {
            NormalizedSlotName = TEXT("normal");
          } else if (bIsDecal && (NormalizedSlotName == TEXT("o") ||
                                  NormalizedSlotName == TEXT("opacity") ||
                                  NormalizedSlotName == TEXT("opacitymasked") ||
                                  NormalizedSlotName == TEXT("opacitymask"))) {
            NormalizedSlotName = TEXT("opacity");
          } else if (bIsDecal && (NormalizedSlotName == TEXT("orm") ||
                                  NormalizedSlotName == TEXT("ormh"))) {
            NormalizedSlotName = TEXT("orm");
          }
          const bool bIsPlantAsset = AssetType == TEXT("3dplant");
          if (bIsPlantAsset &&
              (NormalizedSlotName == TEXT("al") ||
               NormalizedSlotName == TEXT("d") ||
               NormalizedSlotName == TEXT("bc") ||
               NormalizedSlotName == TEXT("diffuse") ||
               NormalizedSlotName == TEXT("basecolor") ||
               NormalizedSlotName == TEXT("albedo"))) {
            NormalizedSlotName = TEXT("albedo");
          } else if (bIsPlantAsset &&
                     (NormalizedSlotName == TEXT("n") ||
                      NormalizedSlotName == TEXT("normal") ||
                      NormalizedSlotName == TEXT("nrm"))) {
            NormalizedSlotName = TEXT("normal");
          } else if (bIsPlantAsset &&
                     (NormalizedSlotName == TEXT("orm") ||
                      NormalizedSlotName == TEXT("ormh"))) {
            NormalizedSlotName = TEXT("orm");
          } else if (bIsPlantAsset &&
                     (NormalizedSlotName == TEXT("o") ||
                      NormalizedSlotName == TEXT("opacity") ||
                      NormalizedSlotName == TEXT("opacitymask") ||
                      NormalizedSlotName == TEXT("opacitymasked") ||
                      NormalizedSlotName == TEXT("opacity_masked") ||
                      NormalizedSlotName == TEXT("alpha"))) {
            NormalizedSlotName = TEXT("opacity");
          } else if (bIsPlantAsset &&
                     (NormalizedSlotName == TEXT("ao") ||
                      NormalizedSlotName == TEXT("occlusion"))) {
            NormalizedSlotName = TEXT("ao");
          } else if (bIsPlantAsset &&
                     (NormalizedSlotName == TEXT("m") ||
                      NormalizedSlotName == TEXT("metalness") ||
                      NormalizedSlotName == TEXT("metallic"))) {
            NormalizedSlotName = TEXT("metalness");
          } else if (bIsPlantAsset &&
                     (NormalizedSlotName == TEXT("r") ||
                      NormalizedSlotName == TEXT("roughness"))) {
            NormalizedSlotName = TEXT("roughness");
          } else if (bIsPlantAsset &&
                     (NormalizedSlotName == TEXT("e") ||
                      NormalizedSlotName == TEXT("emissive"))) {
            NormalizedSlotName = TEXT("emissive");
          } else if (bIsPlantAsset &&
                     (NormalizedSlotName == TEXT("t") ||
                      NormalizedSlotName == TEXT("translucency") ||
                      NormalizedSlotName == TEXT("subsurface") ||
                      NormalizedSlotName == TEXT("ssc"))) {
            NormalizedSlotName = TEXT("translucency");
          } else if (bIsSurface && NormalizedSlotName == TEXT("bcr")) {
            NormalizedSlotName = TEXT("bcr");
          } else if (bIsSurface && (NormalizedSlotName == TEXT("n") || NormalizedSlotName == TEXT("normal"))) {
            NormalizedSlotName = TEXT("normal");
          } else if (bIsSurface && (NormalizedSlotName == TEXT("m") || NormalizedSlotName == TEXT("metalness") || NormalizedSlotName == TEXT("metallic"))) {
            NormalizedSlotName = TEXT("metalness");
          } else if (bIsSurface && (NormalizedSlotName == TEXT("e") || NormalizedSlotName == TEXT("emissive") || NormalizedSlotName == TEXT("emission"))) {
            NormalizedSlotName = TEXT("emissive");
          } else if (NormalizedSlotName == TEXT("orm") ||
                     NormalizedSlotName == TEXT("ormh")) {
            NormalizedSlotName = TEXT("orm");
          } else if (NormalizedSlotName == TEXT("m") ||
                     NormalizedSlotName == TEXT("ordp")) {
            NormalizedSlotName = TEXT("mask");
          } else if (NormalizedSlotName == TEXT("mask")) {
            NormalizedSlotName = TEXT("mask");
          }
          SourceTextureSlotMapByGroup.FindOrAdd(GroupId).Add(
              SourceKey, NormalizedSlotName);
          // 原始 RGBA 文件可被多个植被材质组明确引用，每个组都保留自己的输入。
          if (bIsPlantAsset && FPaths::FileExists(SourceFile)) {
            auto &GroupSources = SourceTextureBySlotByGroup.FindOrAdd(GroupId);
            if (!GroupSources.Contains(NormalizedSlotName)) GroupSources.Add(NormalizedSlotName, SourceFile);
          }
          SourceTextureGroupByPath.Add(SourceKey, GroupId);
          if (!ObjectName.IsEmpty()) {
            SourceTextureObjectNameByPath.Add(SourceKey, ObjectName);
          }
          if (!Resolution.IsEmpty()) {
            SourceTextureResolutionByPath.Add(SourceKey, Resolution.ToUpper());
          }
          if (!MaterialRole.IsEmpty()) {
            SourceTextureMaterialRoleByGroup.Add(GroupId, MaterialRole.ToLower());
          }
          if (SlotObject->TryGetStringField(TEXT("normalMapFormat"),
                                            NormalMapFormat) &&
              !NormalMapFormat.IsEmpty()) {
            SourceTextureNormalFormatMapByGroup.FindOrAdd(GroupId).Add(
                SourceKey, NormalMapFormat.ToLower());
          }
        }
      }
    }

    TArray<UStaticMesh *> ImportedMeshes;
    struct FModelImport {
      FString File, Name, Variant;
      bool bGroupedPlant = false;
      TArray<UStaticMesh*> Staged;
      FString StageFolder;
    };
    TArray<FModelImport> Models;
    TMap<UStaticMesh *, FString> SourceFileByMesh;
    // Model variant key per imported mesh; keys ending with OPAQUE mark cut
    // foliage variants that must use a true Opaque material.
    TMap<UStaticMesh *, FString> VariantKeyByMesh;
    // Variant keys the library export flagged as cut OPAQUE bases. Newer export
    // payloads keep the plain key (for example 01) and add an explicit flag.
    TSet<FString> OpaqueModelVariantKeys;
    TSet<FString> NaniteMaskedModelVariantKeys;
    TMap<FString, TArray<FPlantModelLodEntry>> PlantLodsByVariant;
    TMap<FString, bool> FbxSmoothingGroupCache;
    TMap<int32, TMap<FString, UTexture *>> TextureBySlotByGroup;
    const bool bMultipleTextureGroups = SourceTextureSlotMapByGroup.Num() > 1;

    FString PrimaryModelVariantKey = TEXT("01");
    bool bPrimaryModelVariantResolved = false;
    const TArray<TSharedPtr<FJsonValue>> *ModelFiles = nullptr;
    if (!bIsAtlas && AssetObject->TryGetArrayField(TEXT("modelFiles"), ModelFiles) &&
        ModelFiles != nullptr) {
      TMap<FString, FString> ExplicitVariantByFile;
      bool bHasExplicitModelVariants = false;
      const TArray<TSharedPtr<FJsonValue>> *ModelVariants = nullptr;
      if (AssetObject->TryGetArrayField(TEXT("modelVariants"), ModelVariants) &&
          ModelVariants != nullptr) {
        for (const TSharedPtr<FJsonValue> &VariantValue : *ModelVariants) {
          if (!VariantValue.IsValid() || VariantValue->Type != EJson::Object) {
            continue;
          }
          const TSharedPtr<FJsonObject> VariantObject = VariantValue->AsObject();
          if (!VariantObject.IsValid()) {
            continue;
          }
          FString SourceFile;
          if (!VariantObject->TryGetStringField(TEXT("file"), SourceFile) &&
              !VariantObject->TryGetStringField(TEXT("path"), SourceFile) &&
              !VariantObject->TryGetStringField(TEXT("uri"), SourceFile)) {
            continue;
          }
          FString VariantKey;
          if (SourceFile.IsEmpty() ||
              !ReadModelVariantKey(VariantObject, VariantKey)) {
            continue;
          }
          bool bOpaqueVariant = false;
          VariantObject->TryGetBoolField(TEXT("opaque"), bOpaqueVariant);
          if (bOpaqueVariant || IsOpaqueModelVariantKey(VariantKey)) {
            OpaqueModelVariantKeys.Add(NormalizeModelVariantKey(VariantKey));
          }
          bool bNaniteMaskedVariant = false;
          if (VariantObject->TryGetBoolField(TEXT("naniteMasked"), bNaniteMaskedVariant) && bNaniteMaskedVariant && !bOpaqueVariant) {
            NaniteMaskedModelVariantKeys.Add(NormalizeModelVariantKey(VariantKey));
          }
          ExplicitVariantByFile.Add(NormalizeModelSourceKey(SourceFile), VariantKey);
          bHasExplicitModelVariants = true;
          if (!bPrimaryModelVariantResolved) {
            PrimaryModelVariantKey = NormalizeModelVariantKey(VariantKey);
            bPrimaryModelVariantResolved = true;
          }
        }
      }

      const TArray<FString> UniqueFiles = CollectUniqueModelFiles(*ModelFiles, ExplicitVariantByFile);
      const bool bNumberSinglePlant = bThirdPartyPlant || bFbxPlantModels || bHasExplicitModelVariants;
      bool bHandledModelImport = false;
      if (AssetType == TEXT("3dplant")) {
        struct FPlantModelEntry {
          FString SourceFile;
          FString VariantKey = TEXT("01");
          int32 LodIndex = 0;
        };

        TArray<FPlantModelEntry> PlantModels;
        for (const FString &SourceFile : UniqueFiles) {
          const FString VariantKey = ResolveModelVariantKey(
              SourceFile, ExplicitVariantByFile, PlantModels.Num() + 1);
          FString ParsedVariantKey = VariantKey;
          int32 LodIndex = 0;
          ExtractPlantVariantAndLod(SourceFile, ParsedVariantKey, LodIndex);
          FPlantModelEntry Entry;
          Entry.SourceFile = SourceFile;
          Entry.VariantKey = VariantKey;
          Entry.LodIndex = LodIndex;
          PlantModels.Add(Entry);
        }

        TMap<FString, TArray<FPlantModelEntry>> ByVariant;
        for (const FPlantModelEntry &Entry : PlantModels) {
          ByVariant.FindOrAdd(Entry.VariantKey).Add(Entry);
        }

        TArray<FString> VariantKeys;
        ByVariant.GetKeys(VariantKeys);
        VariantKeys.Sort([](const FString &A, const FString &B) {
          const bool bANumeric = A.IsNumeric();
          const bool bBNumeric = B.IsNumeric();
          if (bANumeric && bBNumeric) {
            return FCString::Atoi(*A) < FCString::Atoi(*B);
          }
          return A.Compare(B) < 0;
        });

        if (!bNaniteMasked && (PlantExportMode.IsEmpty() || PlantExportMode.Equals(TEXT("lod"), ESearchCase::IgnoreCase)))
          CollectPlantModelLodPlan(AssetObject, PlantLodsByVariant);

        for (const FString &VariantKey : VariantKeys) {
          TArray<FPlantModelEntry> &Entries = ByVariant.FindChecked(VariantKey);
          Entries.Sort(
              [](const FPlantModelEntry &A, const FPlantModelEntry &B) {
                if (A.LodIndex != B.LodIndex)
                  return A.LodIndex < B.LodIndex;
                return A.SourceFile < B.SourceFile;
              });

          int32 BaseIndex = INDEX_NONE;
          for (int32 Index = 0; Index < Entries.Num(); Index++) {
            if (Entries[Index].LodIndex == 0) {
              BaseIndex = Index;
              break;
            }
          }
          if (BaseIndex == INDEX_NONE) {
            BaseIndex = 0;
          }
          const FString BaseFile = Entries.IsValidIndex(BaseIndex)
                                       ? Entries[BaseIndex].SourceFile
                                       : FString();
          if (BaseFile.IsEmpty()) {
            continue;
          }

          // 裁切版本由 Op 目录区分，沿用相同的网格名称。
          const bool bIncludeVariant = bNumberSinglePlant || VariantKeys.Num() > 1;
          const FString BaseMeshName = BuildPlantMeshName(
              PlantObjectIdentifier, bIncludeVariant ? VariantKey : FString());

          Models.Add({BaseFile, BaseMeshName, VariantKey, true});
        }
        bHandledModelImport = !Models.IsEmpty();
      }

      if (!bHandledModelImport) {
        const int32 ValidModelCount = UniqueFiles.Num();
        int32 ImportedModelIndex = 0;
        for (const FString &SourceFile : UniqueFiles) {
          FString ModelAssetName;
          const FString VariantKey = ResolveModelVariantKey(
              SourceFile, ExplicitVariantByFile, ImportedModelIndex + 1);
          if (bIs3DAsset) {
            ModelAssetName = FString::Printf(TEXT("SM_%s_%s"),
                                             *EnvironmentStem, *VariantKey);
          } else if (AssetType == TEXT("3dplant")) {
            const bool bIncludeVariant = bNumberSinglePlant || ValidModelCount > 1;
            ModelAssetName = BuildPlantMeshName(
                PlantObjectIdentifier, bIncludeVariant ? VariantKey : FString());
          } else {
            ModelAssetName = FString::Printf(TEXT("SM_%s_%s"), *AssetStem,
                                             *DetectModelSuffix(SourceFile));
          }
          Models.Add({SourceFile, ModelAssetName, VariantKey});
          ImportedModelIndex += 1;
        }
      }
    }

    if (bIs3DAsset && !bPrimaryModelVariantResolved && ModelFiles) {
      TMap<FString, FString> EmptyVariantMap;
      for (const TSharedPtr<FJsonValue> &FileValue : *ModelFiles) {
        if (!FileValue.IsValid() || FileValue->Type != EJson::String) {
          continue;
        }
        const FString SourceFile = FileValue->AsString();
        PrimaryModelVariantKey =
            ResolveModelVariantKey(SourceFile, EmptyVariantMap, 1);
        bPrimaryModelVariantResolved = true;
        break;
      }
    }
    if (Dependencies.bSelective) {
      if (Models.IsEmpty()) {
        FailureMessage = TEXT("没有可导入的模型文件");
        GAssetHiveImportFailed = true;
        continue;
      }
      Dependencies.bCreateMissing = false;
      TArray<FAssetData> InFolder;
      auto& Registry = FAssetRegistryModule::GetRegistry();
      if (IFileManager::Get().DirectoryExists(*FPackageName::LongPackageNameToFilename(MeshFolder)))
        Registry.ScanPathsSynchronous({MeshFolder});
      Registry.GetAssetsByPath(FName(*MeshFolder), InFolder);
      const bool bHasMeshes = InFolder.ContainsByPredicate([](const FAssetData& Data) {
        return Data.IsInstanceOf(UStaticMesh::StaticClass());
      });
      // Some factories emit several meshes for one file. Index their original source
      // once so a dependency-only reimport can use existing slots without running the factory.
      TMultiMap<FString, UStaticMesh*> ExistingBySource;
      if (!Dependencies.bOverwriteMeshes) {
        for (const FAssetData& Data : InFolder) {
          if (!Data.IsInstanceOf(UStaticMesh::StaticClass())) continue;
          UStaticMesh* Mesh = Cast<UStaticMesh>(Data.GetAsset());
          if (!Mesh || !Mesh->GetAssetImportData()) continue;
          const FString Source = Mesh->GetAssetImportData()->GetFirstFilename();
          if (!Source.IsEmpty()) ExistingBySource.Add(NormalizeModelSourceKey(Source), Mesh);
        }
      }
      int32 ModelIndex = 0;
      for (auto& Model : Models) {
        UStaticMesh* Expected = nullptr;
        const bool bOccupied = FindAssetHiveOverwriteTarget(MeshFolder / Model.Name, Model.Name, Expected);
        if (bOccupied && !Expected) break;
        if (!Dependencies.bOverwriteMeshes) {
          ExistingBySource.MultiFind(NormalizeModelSourceKey(Model.File), Model.Staged);
          if (Expected) Model.Staged.AddUnique(Expected);
          if (!Model.Staged.IsEmpty()) {
            for (UStaticMesh* Mesh : Model.Staged) Staging.Targets.Add(Mesh, Mesh);
            continue;
          }
        }
        if (!bHasMeshes && !Expected) {
          Dependencies.bCreateMissing = true;
          continue;
        }
        // A multi-node FBX can produce several object names. Classify its actual factory
        // outputs before letting anything write to the destination.
        Model.StageFolder = Staging.GetFolder() / FString::FromInt(++ModelIndex);
        ImportStaticMeshAsset(AssetToolsModule, Model.File, Model.StageFolder, Model.Name,
                              !bTempAsset && (bIs3DAsset || PlantProfile.bNanite), &Model.Staged);
        if (Model.Staged.IsEmpty()) {
          GAssetHiveImportFailed = true;
          FailureMessage = TEXT("模型导入失败：") + Model.File;
          break;
        }
        for (UStaticMesh* Mesh : Model.Staged) {
          UStaticMesh* Target = nullptr;
          if (FindAssetHiveOverwriteTarget(MeshFolder / Mesh->GetName(), Mesh->GetName(), Target)) {
            if (Target) Staging.Targets.Add(Mesh, Target);
          } else Dependencies.bCreateMissing = true;
        }
      }
      if (GAssetHiveImportFailed) continue;
      if (Dependencies.bCreateMissing) {
        if (FirstImportError.IsEmpty() && bPrepareCommonOnFirstImport && !bPreparedCommonForNewMesh) {
          bPreparedCommonForNewMesh = PrepareAssetHiveCommonForNewMesh();
          if (!bPreparedCommonForNewMesh) FirstImportError = TEXT("无法准备 AssetHive 公共材质");
        }
        if (!FirstImportError.IsEmpty()) {
          if (Staging.Targets.IsEmpty()) {
            GAssetHiveImportFailed = true;
            FailureMessage = FirstImportError;
            continue;
          }
          bSkippedNewMeshes = true;
          Dependencies.bCreateMissing = false;
        }
      }
      if (!bHasMeshes && Staging.Targets.IsEmpty()) Dependencies.bSelective = false;
    }
    bool bReadNamedDependencies = bNamedZionMaterial && FirstImportError.IsEmpty() &&
        (Dependencies.bCreateMissing || Dependencies.UpdatesDependencies() || AssetCount > 1);
    TMap<int32, FString> NamedMaterialNames, NamedMaterialSignatures, NamedMaterialCacheKeys;
    const auto NamedOutputStem = [&](int32 Group) {
      return NamedMaterialNames.FindRef(Group);
    };
    TMap<FString, int32> NamedGroupsByName;
    TMap<int32, AssetHiveMaskMaterials::FConfig> MaskConfigs;
    const TArray<TSharedPtr<FJsonValue>> *MaterialGroups = nullptr;
    if (AssetObject->TryGetArrayField(TEXT("materialGroups"), MaterialGroups) && MaterialGroups != nullptr) {
      for (const TSharedPtr<FJsonValue> &GroupValue : *MaterialGroups) {
        if (!GroupValue.IsValid() || GroupValue->Type != EJson::Object) continue;
        const TSharedPtr<FJsonObject> GroupObject = GroupValue->AsObject();
        if (!GroupObject.IsValid()) continue;
        FString MaterialRole;
        double GroupIdValue = 1.0;
        GroupObject->TryGetStringField(TEXT("materialRole"), MaterialRole);
        GroupObject->TryGetNumberField(TEXT("groupId"), GroupIdValue);
        if (EnvironmentProfile.bMask && (!Dependencies.bSelective || Dependencies.bOverwriteMaterials || Dependencies.bCreateMissing)) {
          const TSharedPtr<FJsonObject>* MaskObject = nullptr;
          GroupObject->TryGetObjectField(TEXT("maskMaterial"), MaskObject);
          AssetHiveMaskMaterials::FConfig Config;
          if (!AssetHiveMaskMaterials::Parse(MaskObject ? *MaskObject : nullptr, Config, FailureMessage)) {
            GAssetHiveImportFailed = true;
            break;
          }
          MaskConfigs.Add(FMath::Max(1, static_cast<int32>(GroupIdValue)), MoveTemp(Config));
        }
        bool bOpacityInDiffuseAlpha = false;
        if (AssetType == TEXT("3dplant") && bIsZionAsset &&
            GroupObject->TryGetBoolField(TEXT("opacityInDiffuseAlpha"), bOpacityInDiffuseAlpha) && bOpacityInDiffuseAlpha) {
          DiffuseAlphaGroups.Add(FMath::Max(1, static_cast<int32>(GroupIdValue)));
        }
        if (!MaterialRole.IsEmpty()) {
          SourceTextureMaterialRoleByGroup.Add(FMath::Max(1, static_cast<int32>(GroupIdValue)), MaterialRole.ToLower());
        }
        if (bReadNamedDependencies) {
          FString Name, Signature;
          GroupObject->TryGetStringField(TEXT("materialName"), Name);
          GroupObject->TryGetStringField(TEXT("textureSignature"), Signature);
          Name = AssetHiveZion3DMaterials::Stem(Name);
          const int32 GroupId = FMath::Max(1, static_cast<int32>(GroupIdValue));
          if (Name.IsEmpty() || MakeSafeObjectName(Name) != Name || Signature.Len() != 64 ||
              NamedMaterialNames.Contains(GroupId)) {
            GAssetHiveImportFailed = true;
            FailureMessage = TEXT("Zion 3D 材质组名称或纹理签名无效");
            break;
          }
          const FString Key = AssetHiveZion3DMaterials::Key(Name);
					const FString OutputKey = AssetHiveZion3DMaterials::Key(Name);
					const FString CacheKey = (AssetDestinationPath / ZionCategoryFolder).ToLower() + TEXT("|") + OutputKey;
          if (NamedGroupsByName.Contains(Key)) {
            GAssetHiveImportFailed = true;
            FailureMessage = FString::Printf(TEXT("同一资产内材质名称 %s 重复，请合并其贴图组"), *Name);
            break;
          }
          NamedGroupsByName.Add(Key, GroupId);
          if (const FSharedZion3DMaterial* Existing = SharedZion3DMaterials.Find(CacheKey)) {
            if (Existing->Signature != Signature || Existing->ParentType != NamedParentType) {
              GAssetHiveImportFailed = true;
              FailureMessage = FString::Printf(TEXT("同名材质 %s 的纹理或父材质分类冲突"), *Name);
              break;
            }
          }
          NamedMaterialNames.Add(GroupId, Name);
          NamedMaterialSignatures.Add(GroupId, Signature);
          NamedMaterialCacheKeys.Add(GroupId, CacheKey);
        }
      }
    }
		if (EnvironmentProfile.bMask && (!Dependencies.bSelective || Dependencies.bOverwriteMaterials || Dependencies.bCreateMissing) && MaskConfigs.IsEmpty()) {
			GAssetHiveImportFailed = true;
			if (FailureMessage.IsEmpty()) FailureMessage = TEXT("通道组缺少 Mask 材质配置，请重新导出");
		}
    if (EnvironmentProfile.bMask && GAssetHiveImportFailed) continue;
    if (bReadNamedDependencies && (GAssetHiveImportFailed || NamedGroupsByName.IsEmpty())) {
      if (Dependencies.bCreateMissing || Dependencies.UpdatesDependencies()) {
        GAssetHiveImportFailed = true;
        if (FailureMessage.IsEmpty()) FailureMessage = TEXT("Zion 3D 缺少命名材质组");
        UE_LOG(LogTemp, Error, TEXT("AssetHive: %s: %s"), *AssetName, *FailureMessage);
        continue;
      }
      bReadNamedDependencies = false;
      GAssetHiveImportFailed = false;
      FailureMessage.Reset();
    }

    const auto TextureSlotForFile = [&](const FString& SourceKey, const FString& SourceFile, int32 GroupId) {
      const auto* Group = SourceTextureSlotMapByGroup.Find(GroupId);
      const FString* ExplicitSlot = Group ? Group->Find(SourceKey) : nullptr;
      return ExplicitSlot ? *ExplicitSlot : DetectTextureSlot(SourceFile);
    };

    // Resolve the parents this asset will use before creating any mesh or texture packages.
    TOptional<FString> MissingParent;
		if (bIsSurface && !bSurface3DMaterial && !LoadObject<UMaterialInterface>(nullptr, *GetSurfaceParentPath(SurfaceResolution))) {
      MissingParent = GetSurfaceParentPath(SurfaceResolution);
    } else if (bIsDecal && !UAssetHiveSettings::GetDecalParentMaterial(DecalParentMode)) {
      MissingParent = UAssetHiveSettings::GetDecalParentMaterialPath(DecalParentMode);
		} else if ((bUsesObjectMaterial || bSurface3DMaterial) && !EnvironmentProfile.bMask && !bNamedZion3D && Dependencies.bCreateMissing) {
      TMap<int32, bool> MaskedByGroup;
      const TArray<TSharedPtr<FJsonValue>>* Files = nullptr;
      if (EnvironmentProfile.bBaseFamily && AssetObject->TryGetArrayField(TEXT("textureFiles"), Files)) {
        for (const auto& File : *Files) {
          if (!File.IsValid() || File->Type != EJson::String) continue;
          const FString SourceFile = File->AsString();
          if (!FPaths::FileExists(SourceFile)) continue;
          const FString Key = NormalizePathLower(SourceFile);
          const int32 GroupId = FMath::Max(1, SourceTextureGroupByPath.FindRef(Key));
          const FString Slot = TextureSlotForFile(Key, SourceFile, GroupId);
          if (!Slot.IsEmpty()) MaskedByGroup.FindOrAdd(GroupId) |= Slot == TEXT("opacity");
        }
      }
      if (MaskedByGroup.IsEmpty()) MaskedByGroup.Add(1, false);
      TSet<bool> CheckedModes;
      for (const auto& Group : MaskedByGroup) {
        if (CheckedModes.Contains(Group.Value)) continue;
        CheckedModes.Add(Group.Value);
        if (!UAssetHiveSettings::GetAssetParentMaterial(EnvironmentProfile.TypeKey, Group.Value)) {
          MissingParent = UAssetHiveSettings::GetAssetParentMaterialPath(EnvironmentProfile.TypeKey, Group.Value);
          break;
        }
      }
    }
    if (MissingParent.IsSet()) {
      GAssetHiveImportFailed = true;
      FailureMessage = MissingParent->IsEmpty()
          ? FString::Printf(TEXT("%s 未配置父材质"), *AssetName)
          : FString::Printf(TEXT("缺少父材质：%s"), **MissingParent);
      UE_LOG(LogTemp, Error, TEXT("AssetHive: %s: %s"), *AssetName, *FailureMessage);
      continue;
    }

    for (const auto& Model : Models) {
      SetStageProgress(static_cast<float>(FMath::Clamp(AssetBaseProgress + 8, 0, 99)),
          FString::Printf(TEXT("导入模型: %s"), *FPaths::GetCleanFilename(Model.File)));
      TArray<UStaticMesh*> Meshes = Model.Staged;
      if (Meshes.IsEmpty()) {
        if (bSkippedNewMeshes) continue;
        ImportStaticMeshAsset(AssetToolsModule, Model.File, MeshFolder, Model.Name,
                              !bTempAsset && (!bIsModelAsset || bIs3DAsset || PlantProfile.bNanite), &Meshes);
      }
      if (Meshes.IsEmpty()) {
        GAssetHiveImportFailed = true;
        FailureMessage = TEXT("模型导入失败：") + Model.File;
        continue;
      }
      for (UStaticMesh* Mesh : Meshes) {
        const bool bBasePlantMesh = Model.bGroupedPlant && Mesh == Meshes[0];
        const bool bExisting = Staging.Targets.Contains(Mesh);
        if (!bExisting && bSkippedNewMeshes) continue;
        if (!Model.Staged.IsEmpty() && !bExisting) {
          Mesh = Cast<UStaticMesh>(Staging.PublishNewAsset(Mesh, Model.StageFolder, MeshFolder));
          if (!Mesh) {
            GAssetHiveImportFailed = true;
            FailureMessage = TEXT("无法创建新网格：") + Model.File;
            continue;
          }
        }
        if (bBasePlantMesh && (!bExisting || Dependencies.bOverwriteMeshes)) {
          if (const auto* Lods = PlantLodsByVariant.Find(Model.Variant)) {
            const int32 Merged = ImportPlantCustomLods(AssetToolsModule, Mesh, *Lods,
                Dependencies.bSelective ? Staging.GetFolder() : MeshFolder, Mesh->GetName());
            const int32 ExpectedLods = static_cast<int32>(Algo::CountIf(*Lods, [](const FPlantModelLodEntry& Lod) { return Lod.LodIndex > 0; }));
            if (bExisting && Merged != ExpectedLods) {
              GAssetHiveImportFailed = true;
              FailureMessage = TEXT("模型 LOD 导入不完整：") + Model.File;
              continue;
            }
          }
        }
        ImportedMeshes.Add(Mesh);
        SourceFileByMesh.Add(Mesh, Model.File);
        VariantKeyByMesh.Add(Mesh, Model.Variant);
        if (!bExisting && bCreateFoliageForAsset && bUsesFoliageFolders)
          CreateFoliageTypeAsset(AssetFolder, Model.Name, Mesh, &Dependencies);
        if (Model.bGroupedPlant && Model.Staged.IsEmpty()) break;
      }
    }
    if (GAssetHiveImportFailed) continue;
    // OPAQUE foliage exports must not carry billboard textures or
    // MI_Billboard_* instances. New desktop payloads set billboardExcluded
    // explicitly, so a masked fallback variant cannot re-enable billboard.
    // Keep the legacy all-opaque heuristic for older payloads.
    bool bBillboardExcluded = false;
    AssetObject->TryGetBoolField(TEXT("billboardExcluded"), bBillboardExcluded);
    const bool bHasMaskedModelVariant =
        AssetType == TEXT("3dplant") &&
        HasMaskedPlantModelVariant(VariantKeyByMesh, OpaqueModelVariantKeys);
    const bool bAllModelVariantsOpaque =
        AssetType == TEXT("3dplant") && VariantKeyByMesh.Num() > 0 &&
        !bHasMaskedModelVariant;
    const bool bSuppressBillboardExport =
        bNaniteMasked || bBillboardExcluded || bAllModelVariantsOpaque ||
        (!PlantExportMode.IsEmpty() && !PlantExportMode.Equals(TEXT("lod"), ESearchCase::IgnoreCase));
    TMap<UStaticMesh*, TArray<int32>> NamedGroupsByMesh;
    // An already imported named group can live in a sibling asset's folder.
    // Resolve only from its bound slot, within the same export category.
    TMap<int32, FString> NamedOwnerFolders, PlantTextureFolders, PlantTextureStems;
    TMap<UStaticMesh*, TSet<int32>> NamedBillboardSlotsByMesh;
    TSet<int32> ReferencedNamedGroups, NewMeshGroups;
    if (bReadNamedDependencies) {
      // Read every imported model's authored slots before creating any MI.
      // Slot order and the model's variant number never select a material.
      TArray<FString> Unmatched;
      TSet<FString> ExcludedPlantMaterials;
      const TArray<TSharedPtr<FJsonValue>> *ExcludedNames = nullptr;
      if (bNamedZionPlant && bSuppressBillboardExport &&
          AssetObject->TryGetArrayField(TEXT("excludedPlantMaterialNames"), ExcludedNames) && ExcludedNames) {
        for (const auto &Name : *ExcludedNames) {
          if (Name.IsValid() && Name->Type == EJson::String)
            ExcludedPlantMaterials.Add(AssetHiveZion3DMaterials::Key(Name->AsString()));
        }
      }
      for (UStaticMesh* Mesh : ImportedMeshes) {
        if (!Mesh) continue;
        TArray<int32>& Assignments = NamedGroupsByMesh.Add(Mesh);
        for (const FStaticMaterial& Slot : Mesh->GetStaticMaterials()) {
          const int32 Group = AssetHiveZion3DMaterials::FindGroup(Slot, NamedGroupsByName);
          const int32 SlotIndex = Assignments.Num();
          Assignments.Add(Group);
          const FString SlotKey = AssetHiveZion3DMaterials::Key(
              (Slot.ImportedMaterialSlotName.IsNone() ? Slot.MaterialSlotName : Slot.ImportedMaterialSlotName).ToString());
          if (bNamedZionPlant && (ExcludedPlantMaterials.Contains(SlotKey) ||
              SourceTextureMaterialRoleByGroup.FindRef(Group) == TEXT("billboard"))) {
            NamedBillboardSlotsByMesh.FindOrAdd(Mesh).Add(SlotIndex);
            if (bSuppressBillboardExport) continue;
          }
          if (Group == INDEX_NONE && !Staging.Targets.Contains(Mesh)) {
            Unmatched.Add(FString::Printf(TEXT("%s: %s（原名 %s）"), *Mesh->GetName(),
                *Slot.MaterialSlotName.ToString(), *Slot.ImportedMaterialSlotName.ToString()));
          } else if (Group != INDEX_NONE) {
            ReferencedNamedGroups.Add(Group);
            if (!Staging.Targets.Contains(Mesh)) NewMeshGroups.Add(Group);
          }
        }
      }
      if (bNamedZionPlant && !bSuppressBillboardExport) {
        const TArray<TSharedPtr<FJsonValue>> *Lods = nullptr;
        if (AssetObject->TryGetArrayField(TEXT("modelLods"), Lods) && Lods) {
          for (const auto &Lod : *Lods) {
            if (!Lod.IsValid() || Lod->Type != EJson::Object) continue;
            FString Role;
            double GroupValue = 0;
            const auto Object = Lod->AsObject();
            Object->TryGetStringField(TEXT("materialRole"), Role);
            if (!Role.Equals(TEXT("billboard"), ESearchCase::IgnoreCase)) continue;
            Object->TryGetNumberField(TEXT("materialGroupId"), GroupValue);
            const int32 Group = static_cast<int32>(GroupValue);
            if (!NamedMaterialNames.Contains(Group) ||
                !SourceTextureMaterialRoleByGroup.FindRef(Group).Equals(TEXT("billboard"), ESearchCase::IgnoreCase)) {
              Unmatched.Add(TEXT("Billboard LOD 缺少唯一对应的命名纹理组"));
            } else {
              ReferencedNamedGroups.Add(Group);
              FString Variant;
              if (!ReadModelVariantKey(Object, Variant) ||
                  ImportedMeshes.ContainsByPredicate([&](UStaticMesh* Mesh) {
                    return !Staging.Targets.Contains(Mesh) && VariantKeyByMesh.FindRef(Mesh) == Variant;
                  })) NewMeshGroups.Add(Group);
            }
          }
        }
      }
      if ((Dependencies.bCreateMissing && !Unmatched.IsEmpty()) ||
          ((Dependencies.bCreateMissing || Dependencies.UpdatesDependencies()) && ReferencedNamedGroups.IsEmpty())) {
        GAssetHiveImportFailed = true;
        FailureMessage = Unmatched.IsEmpty() ? TEXT("模型没有可匹配的材质槽")
            : TEXT("材质槽未找到同名纹理套组：") + FString::Join(Unmatched, TEXT("；"));
        UE_LOG(LogTemp, Error, TEXT("AssetHive: %s"), *FailureMessage);
        continue;
      }
      for (const int32 Group : ReferencedNamedGroups) {
        if (!bNamedZion3D || EnvironmentProfile.bMask || !NewMeshGroups.Contains(Group)) continue;
        bool bMasked = false;
        if (const auto* Slots = SourceTextureSlotMapByGroup.Find(Group)) {
          for (const auto& Slot : *Slots) bMasked |= Slot.Value == TEXT("opacity");
        }
        bMasked &= EnvironmentProfile.bBaseFamily;
        if (!UAssetHiveSettings::GetAssetParentMaterial(EnvironmentProfile.TypeKey, bMasked)) {
          GAssetHiveImportFailed = true;
          FailureMessage = TEXT("缺少父材质：") + UAssetHiveSettings::GetAssetParentMaterialPath(EnvironmentProfile.TypeKey, bMasked);
          break;
        }
      }
      if (GAssetHiveImportFailed) {
        UE_LOG(LogTemp, Error, TEXT("AssetHive: %s: %s"), *AssetName, *FailureMessage);
        continue;
      }
    }
    if (bReadNamedDependencies && Dependencies.UpdatesDependencies() && Dependencies.bSelective) {
      const FString CategoryPath = FPaths::GetPath(AssetFolder);
      auto RememberOwner = [&](TMap<int32, FString>& Owners, int32 Group, const FString& Value) {
        if (const FString* Known = Owners.Find(Group); Known && *Known != Value) {
          GAssetHiveImportFailed = true;
          FailureMessage = TEXT("同一命名材质组引用了多个导出位置：") + NamedMaterialNames.FindRef(Group);
        } else {
          Owners.Add(Group, Value);
        }
      };
      for (const auto& Entry : Staging.Targets) {
        for (const FStaticMaterial& Slot : Entry.Value->GetStaticMaterials()) {
          const int32 Group = AssetHiveZion3DMaterials::FindGroup(Slot, NamedGroupsByName);
          const auto* MI = Cast<UMaterialInstanceConstant>(Slot.MaterialInterface);
          if (!MI || !ReferencedNamedGroups.Contains(Group)) continue;
          const FString MIFolder = FPaths::GetPath(MI->GetPackage()->GetName());
          const FString Owner = FPaths::GetPath(MIFolder);
          if (FPaths::GetPath(Owner) != CategoryPath ||
              FPaths::GetCleanFilename(MIFolder) != FPaths::GetCleanFilename(MaterialFolder)) continue;
          if (bNamedZion3D) {
            if (MI->GetName() == TEXT("MI_") + NamedOutputStem(Group))
              RememberOwner(NamedOwnerFolders, Group, Owner);
            continue;
          }
          FString OwnerName = FPaths::GetCleanFilename(Owner);
          if (bOpaquePlantSet) OwnerName.RemoveFromEnd(TEXT("_Op"));
          const FString Stem = BuildPlantMaterialStem(OwnerName, NamedMaterialNames.FindRef(Group),
              Group, ReferencedNamedGroups.Num() > 1);
          const FString MIBase = TEXT("MI_") + Stem;
          if (MI->GetName() != MIBase && !MI->GetName().StartsWith(MIBase + TEXT("_"))) continue;
          RememberOwner(NamedOwnerFolders, Group, Owner);
          for (const FTextureParameterValue& Parameter : MI->TextureParameterValues) {
            const UTexture* Texture = Parameter.ParameterValue;
            if (!Texture) continue;
            const FString TexFolder = FPaths::GetPath(Texture->GetPackage()->GetName());
            const FString TexOwner = FPaths::GetPath(TexFolder);
            if (FPaths::GetPath(TexOwner) != CategoryPath || FPaths::GetCleanFilename(TexFolder) != TEXT("Tex")) continue;
            FString TexOwnerName = FPaths::GetCleanFilename(TexOwner);
            if (bOpaquePlantSet) TexOwnerName.RemoveFromEnd(TEXT("_Op"));
            const FString TextureStem = BuildPlantMaterialStem(TexOwnerName, NamedMaterialNames.FindRef(Group),
                Group, ReferencedNamedGroups.Num() > 1);
            FString Suffix = Texture->GetName();
            if (!Suffix.RemoveFromStart(TEXT("T_") + TextureStem + TEXT("_"))) continue;
            if (Suffix != TEXT("D") && Suffix != TEXT("N") && Suffix != TEXT("ORM") &&
                Suffix != TEXT("O") && Suffix != TEXT("SSC")) continue;
            RememberOwner(PlantTextureFolders, Group, TexFolder);
            RememberOwner(PlantTextureStems, Group, TextureStem);
          }
        }
      }
      if (GAssetHiveImportFailed) continue;
    }
    const TArray<TSharedPtr<FJsonValue>> *TextureFiles = nullptr;
    const bool bProcessDependencies = Dependencies.bCreateMissing || Dependencies.UpdatesDependencies() || bReadNamedDependencies;
    if (bProcessDependencies && AssetObject->TryGetArrayField(TEXT("textureFiles"), TextureFiles) &&
        TextureFiles != nullptr) {
      for (const TSharedPtr<FJsonValue> &FileValue : *TextureFiles) {
        if (!FileValue.IsValid() || FileValue->Type != EJson::String) {
          continue;
        }
        const FString SourceFile = FileValue->AsString();
        if (!FPaths::FileExists(SourceFile)) {
          UE_LOG(LogTemp, Warning, TEXT("Source file missing: %s"),
                 *SourceFile);
          continue;
        }
        const FString SourceKey = NormalizePathLower(SourceFile);
        const int32 GroupId =
            SourceTextureGroupByPath.Contains(SourceKey)
                ? FMath::Max(1, SourceTextureGroupByPath[SourceKey])
                : 1;
        TGuardValue<bool> GroupCreation(Dependencies.bCreateMissing,
            Dependencies.bCreateMissing && (!bReadNamedDependencies || NewMeshGroups.Contains(GroupId)));
        if (bNamedZionMaterial) {
          if (!ReferencedNamedGroups.Contains(GroupId)) continue;
          if (const FSharedZion3DMaterial* Existing = SharedZion3DMaterials.Find(NamedMaterialCacheKeys.FindRef(GroupId))) {
            TextureBySlotByGroup.FindOrAdd(GroupId) = Existing->Textures;
            continue;
          }
        }
        if (bSuppressBillboardExport) {
          const FString *GroupMaterialRole =
              SourceTextureMaterialRoleByGroup.Find(GroupId);
          if (GroupMaterialRole &&
              GroupMaterialRole->Equals(TEXT("billboard"),
                                        ESearchCase::IgnoreCase)) {
            continue;
          }
        }
        const FString SlotName = TextureSlotForFile(SourceKey, SourceFile, GroupId);
        const bool bNormalSlot = SlotName == TEXT("normal");
        const bool bFlipGreenForOpenGL =
            bNormalSlot &&
            SourceTextureNormalFormatMapByGroup.FindOrAdd(GroupId).Contains(
                SourceKey) &&
            SourceTextureNormalFormatMapByGroup.FindOrAdd(GroupId)[SourceKey] ==
                TEXT("opengl");
        if (!SlotName.IsEmpty() &&
            !SourceTextureBySlotByGroup.FindOrAdd(GroupId).Contains(SlotName)) {
          SourceTextureBySlotByGroup.FindOrAdd(GroupId).Add(SlotName,
                                                            SourceFile);
        }
        const bool bAllowDisplacementSlot = AssetType == TEXT("surface") ||
                                            AssetType == TEXT("3d") ||
                                            AssetType == TEXT("3dplant");
        const bool bIsPlant = AssetType == TEXT("3dplant");
        const bool bAllowAsset3DSlots =
            bUsesObjectMaterial &&
            (SlotName == TEXT("albedo") || SlotName == TEXT("normal") ||
             SlotName == TEXT("orm") || SlotName == TEXT("mask") || SlotName == TEXT("uv2ao") ||
             SlotName == TEXT("opacity") || SlotName == TEXT("emissive") ||
             SlotName == TEXT("metalness") || SlotName == TEXT("roughness") ||
             SlotName == TEXT("ao") || SlotName == TEXT("displacement") ||
             SlotName == TEXT("subsurfacecolor") ||
             SlotName == TEXT("translucency"));
        const bool bAllowPlantSlots =
            bIsPlant &&
            (SlotName == TEXT("albedo") || SlotName == TEXT("normal") ||
             SlotName == TEXT("orm") || SlotName == TEXT("opacity") ||
             SlotName == TEXT("ao") || SlotName == TEXT("metalness") ||
             SlotName == TEXT("emissive") ||
             SlotName == TEXT("mask") || SlotName == TEXT("roughness") ||
             SlotName == TEXT("subsurfacecolor") ||
             ((SlotName == TEXT("displacement") ||
               SlotName == TEXT("translucency")) &&
              bAllowDisplacementSlot));
        const bool bAllow3DSlots = bAllowAsset3DSlots || bAllowPlantSlots;
        const bool bAllowDecalSlots =
            SlotName == TEXT("albedo") || SlotName == TEXT("normal") ||
            SlotName == TEXT("opacity") || SlotName == TEXT("orm") ||
            SlotName == TEXT("displacement");
        const bool bAllowHdriSlots = SlotName == TEXT("hdr");
        // Surface 的 Height / Displacement（2026-10-27）：只作为独立纹理导入
        // （后缀 _Dis），不参与材质实例参数；其余槽位按 BCR / N / AO / M（可选）。
        const bool bAllowSurfaceSlots =
						bIsSurface && (bSurface3DMaterial
							? (SlotName == TEXT("albedo") || SlotName == TEXT("normal") || SlotName == TEXT("orm") ||
									SlotName == TEXT("opacity") || SlotName == TEXT("emissive"))
							: (SlotName == TEXT("bcr") || SlotName == TEXT("normal") ||
                           SlotName == TEXT("ao") ||
                           SlotName == TEXT("metalness") ||
                           SlotName == TEXT("emissive") ||
														SlotName == TEXT("displacement")));
        if ((bIsSurface && !bAllowSurfaceSlots) ||
            (!bIsSurface &&
             ((bIsHdri && !bAllowHdriSlots) ||
              (bIsDecal && !bAllowDecalSlots) ||
              (!bIsHdri && !bIsDecal && !bAllow3DSlots)))) {
          continue;
        }
        const bool bPlantTextureAssetOnly =
            bIsPlant && SlotName != TEXT("albedo");
        // 3dplant albedo is rebuilt post-loop to pack opacity into the alpha
        // channel.
        const bool bPlantAlbedoDeferred =
            bIsPlant && SlotName == TEXT("albedo");
        if (bPlantTextureAssetOnly || bPlantAlbedoDeferred) {
          continue;
        }
        SetStageProgress(
            static_cast<float>(FMath::Clamp(AssetBaseProgress + 16, 0, 99)),
            FString::Printf(TEXT("导入贴图: %s"),
                            *FPaths::GetCleanFilename(SourceFile)));
        UAssetImportTask *Task = NewObject<UAssetImportTask>();
        Task->Filename = SourceFile;
        const FString* NamedOwner = NamedOwnerFolders.Find(GroupId);
        const FString ImportTextureFolder = NamedOwner ? *NamedOwner / TEXT("Tex") : TextureFolder;
        Task->DestinationPath = ImportTextureFolder;
        FString ConfiguredObjectName;
        if ((bIsSurface || bIsDecal || bNamedZion3D) && SourceTextureObjectNameByPath.Contains(SourceKey)) {
          ConfiguredObjectName = MakeSafeObjectName(SourceTextureObjectNameByPath[SourceKey]);
        }
        FString ImportedTextureName = ConfiguredObjectName;
        if (ImportedTextureName.IsEmpty()) {
          if (bNamedZionMaterial) {
            ImportedTextureName = FString::Printf(TEXT("T_%s_%s"),
                *NamedOutputStem(GroupId),
                *(bNamedZionPlant && SlotName == TEXT("albedo") ? FString(TEXT("D")) : To3DTextureSlotSuffix(SlotName)));
          } else if (bUsesObjectMaterial) {
            const FString GroupSegment =
                bMultipleTextureGroups
                    ? FString::Printf(TEXT("_G%03d"), GroupId)
                    : FString();
            ImportedTextureName = FString::Printf(
                TEXT("T_%s_%s%s_%s"), *EnvironmentStem,
                *PrimaryModelVariantKey, *GroupSegment,
                *To3DTextureSlotSuffix(SlotName));
          } else {
            ImportedTextureName =
                bMultipleTextureGroups
                    ? FString::Printf(TEXT("T_%s_%03d_%s"), *AssetStem,
                                      GroupId, *ToSlotSuffix(SlotName))
                    : FString::Printf(TEXT("T_%s_%s"), *AssetStem,
                                      *ToSlotSuffix(SlotName));
          }
        }
		if (bIsSurface) {
			ImportedTextureName = WithSurfaceResolutionSuffix(ImportedTextureName, SurfaceResolution);
		}
        if (bUsesZionFolders) {
          ImportedTextureName = ZionTextureName(ImportTextureFolder, ImportedTextureName, SlotName,
              EnvironmentProfile, SourceTextureResolutionByPath.FindRef(SourceKey), SourceFile);
        }
        UTexture* ExistingTexture = nullptr;
        if (Dependencies.Reuse(ImportTextureFolder, ImportedTextureName, ExistingTexture)) {
          if (ExistingTexture) TextureBySlotByGroup.FindOrAdd(GroupId).Add(SlotName, ExistingTexture);
          continue;
        }
        Task->DestinationName = ImportedTextureName;
        Task->bReplaceExisting = true;
        Task->bAutomated = true;
        Task->bAsync = false;
        Task->bSave = false;

        if (SlotName == TEXT("displacement")) {
          UTextureFactory *Factory = NewObject<UTextureFactory>();
          Factory->CompressionSettings = TC_Masks;
          Factory->ColorSpaceMode = ETextureSourceColorSpace::Linear;
          Task->Factory = Factory;
        } else if (bIsSurface || bIsDecal) {
          UTextureFactory *Factory = NewObject<UTextureFactory>();
          if (SlotName == TEXT("normal")) {
            Factory->CompressionSettings = TC_Normalmap;
            Factory->ColorSpaceMode = ETextureSourceColorSpace::Linear;
          } else if (bIsSurface &&
											(SlotName == TEXT("metalness") || SlotName == TEXT("ao") ||
											(bSurface3DMaterial && (SlotName == TEXT("orm") || SlotName == TEXT("opacity"))))) {
            Factory->CompressionSettings = TC_Masks;
            Factory->ColorSpaceMode = ETextureSourceColorSpace::Linear;
          } else if (bIsDecal && (SlotName == TEXT("opacity") || SlotName == TEXT("orm"))) {
            Factory->CompressionSettings = TC_Masks;
            Factory->ColorSpaceMode = ETextureSourceColorSpace::Linear;
          } else {
            Factory->CompressionSettings = TC_Default;
          }
          Task->Factory = Factory;
        } else if (SlotName == TEXT("mask") || SlotName == TEXT("uv2ao")) {
          UTextureFactory *Factory = NewObject<UTextureFactory>();
          Factory->CompressionSettings = TC_Masks;
          Factory->ColorSpaceMode = ETextureSourceColorSpace::Linear;
          Task->Factory = Factory;
        }

        AssetToolsModule.Get().ImportAssetTasks({Task});

        TArray<UObject *> ImportedObjects;
        AppendImportedObjects(Task, ImportedObjects);
        UE_LOG(LogTemp, Log, TEXT("AssetHive: imported %d texture object(s), %d paths"), ImportedObjects.Num(), Task->ImportedObjectPaths.Num());
        for (UObject *ImportedObject : ImportedObjects) {
          if (UTexture *Texture = Cast<UTexture>(ImportedObject)) {
            // Finish the import build before changing VT/compression settings.
            // Otherwise the in-flight DerivedData can be cancelled while the
            // texture's VT flag already has the new value, tripping UE's
            // (VTData != nullptr) == VirtualTextureStreaming assertion.
            ForceTextureDataReady(Texture);
            Texture->PreEditChange(nullptr);
						if (bSurface3DMaterial) {
							Apply3DAssetTexturePreset(Texture, SlotName, EnvironmentProfile, true);
							const int32 BranchLimit = SurfaceResolution == TEXT("1K") ? 1024 : SurfaceResolution == TEXT("4K") ? 4096 : 2048;
							Texture->MaxTextureSize = FMath::Min(Texture->MaxTextureSize, BranchLimit);
							// 3D Assets 父材质使用 VT 采样，1K 及更小源图也须匹配。
							Texture->VirtualTextureStreaming = true;
						} else if (bUsesObjectMaterial) {
              Apply3DAssetTexturePreset(Texture, SlotName, EnvironmentProfile,
                                        bUseVT);
            } else if (bIsSurface || bIsDecal) {
              const FString Resolution = SourceTextureResolutionByPath.Contains(SourceKey)
                                             ? SourceTextureResolutionByPath[SourceKey]
                                             : TEXT("");
              const bool bDisplacement = SlotName == TEXT("displacement");
              if (bDisplacement) {
                Texture->CompressionSettings = TC_Masks;
                Texture->SRGB = false;
                Texture->CompressionNoAlpha = true;
                Texture->MipGenSettings = TMGS_FromTextureGroup;
                Texture->LODGroup = TEXTUREGROUP_World;
                Texture->LossyCompressionAmount = TLCA_Medium;
                Texture->MaxTextureSize =
                    bIsDecal ? 1024 : (Resolution == TEXT("2K") ? 2048 : 4096);
              } else if (SlotName == TEXT("bcr") || (bIsDecal && SlotName == TEXT("albedo"))) {
                Texture->CompressionSettings = TC_Default;
                Texture->SRGB = true;
                Texture->CompressionNoAlpha = false;
                // Surface 纹理不自动锐化：Mip 生成设置交给 Texture Group。
                Texture->MipGenSettings = TMGS_FromTextureGroup;
                Texture->LODGroup = TEXTUREGROUP_World;
                Texture->LossyCompressionAmount = TLCA_Low;
                Texture->MaxTextureSize = Resolution == TEXT("2K") ? 2048 : 4096;
              } else if (SlotName == TEXT("normal")) {
                Texture->CompressionSettings = TC_Normalmap;
                Texture->SRGB = false;
                Texture->CompressionNoAlpha = true;
                Texture->MipGenSettings = TMGS_FromTextureGroup;
                Texture->LODGroup = TEXTUREGROUP_WorldNormalMap;
                Texture->LossyCompressionAmount = TLCA_Low;
                Texture->MaxTextureSize = Resolution == TEXT("2K") ? 2048 : 4096;
              } else if (bIsDecal && (SlotName == TEXT("opacity") || SlotName == TEXT("orm"))) {
                Texture->CompressionSettings = TC_Masks;
                Texture->SRGB = false;
                Texture->CompressionNoAlpha = true;
                Texture->MipGenSettings = TMGS_FromTextureGroup;
                Texture->LODGroup = TEXTUREGROUP_World;
                Texture->LossyCompressionAmount = TLCA_Medium;
                Texture->MaxTextureSize = 2048;
              } else if (bIsSurface &&
                         (SlotName == TEXT("metalness") ||
                          SlotName == TEXT("ao"))) {
                Texture->CompressionSettings = TC_Masks;
                Texture->SRGB = false;
                Texture->CompressionNoAlpha = true;
                Texture->LODGroup = TEXTUREGROUP_World;
                Texture->LossyCompressionAmount = TLCA_Medium;
                Texture->MaxTextureSize = 2048;
              } else if (bIsSurface && SlotName == TEXT("emissive")) {
                Texture->CompressionSettings = TC_Default;
                Texture->SRGB = true;
                Texture->CompressionNoAlpha = true;
                Texture->LODGroup = TEXTUREGROUP_World;
                Texture->LossyCompressionAmount = TLCA_Medium;
                Texture->MaxTextureSize = 2048;
              }
              // VT 门槛统一按"2K 及以上"（2026-10-27）：Surface / Decal 额外导出的
              // displacement / height（_Dis）与其它贴图同规则 —— Surface 的 _Dis 是 2K，
              // 达到门槛后开 VT；Decal 的 _Dis 仍是 1K，因此保持关闭。
              // 压缩沿用 ORM 规则（TC_Masks、无 sRGB），已在上面各分支内设置。
              Texture->VirtualTextureStreaming =
                  bUseVT && Texture->MaxTextureSize >= 2048;
			  if (bIsSurface) {
				  ApplySurfaceResolution(Texture, SurfaceResolution);
			  }
              // 视差贴花（POM / Triplanar POM）的 _Dis 固定 1K、明确不参与 VT；
              // 普通贴花不下发 displacement 槽位（导出侧只在视差父材质下导出 _Dis）。
              if (bIsDecal && bDisplacement) {
                Texture->MaxTextureSize = 1024;
                Texture->VirtualTextureStreaming = false;
              }
            } else if (SlotName == TEXT("albedo")) {
              Texture->CompressionSettings = TC_Default;
              Texture->SRGB = true;
              Texture->MipGenSettings = TMGS_Sharpen7;
            } else if (SlotName == TEXT("normal")) {
              Texture->CompressionSettings = TC_Normalmap;
              Texture->SRGB = false;
              Texture->MipGenSettings = TMGS_Sharpen4;
            } else if (SlotName == TEXT("roughness") ||
                       SlotName == TEXT("subsurfacecolor")) {
              Texture->CompressionSettings = TC_Masks;
              Texture->SRGB = false;
            } else if (SlotName == TEXT("fuzz") || SlotName == TEXT("mask")) {
              Texture->CompressionSettings = TC_Masks;
              Texture->SRGB = false;
              Texture->CompressionNoAlpha = true;
            }
            if (bNormalSlot) {
              Texture->bFlipGreenChannel = bFlipGreenForOpenGL;
            }
            Texture->PostEditChange();
            Texture->MarkPackageDirty();
            // Complete texture resources without serializing the package.
            ForceTextureDataReady(Texture);
            FinalizeImportedAsset(Texture);
            FAssetRegistryModule::AssetCreated(Texture);
            if (!SlotName.IsEmpty() &&
                !TextureBySlotByGroup.FindOrAdd(GroupId).Contains(SlotName)) {
              TextureBySlotByGroup.FindOrAdd(GroupId).Add(SlotName, Texture);
            }
          }
        }
      }
    }

    TSet<int32> GroupIdSet;
		for (const auto& MaskGroup : MaskConfigs) GroupIdSet.Add(MaskGroup.Key);
    {
      TArray<int32> TextureGroupIds;
      TextureBySlotByGroup.GetKeys(TextureGroupIds);
      for (const int32 Value : TextureGroupIds) {
        GroupIdSet.Add(Value);
      }
      TArray<int32> SourceGroupIds;
      SourceTextureBySlotByGroup.GetKeys(SourceGroupIds);
      for (const int32 Value : SourceGroupIds) {
        GroupIdSet.Add(Value);
      }
    }
    TArray<int32> GroupIds = GroupIdSet.Array();
    if (GroupIds.Num() == 0) {
      GroupIds.Add(1);
    }
    if (!bProcessDependencies) GroupIds.Reset();
    // md §5.2（2026-09-30）：3D Plants 的材质槽顺序对齐 FBX 材质顺序——Atlas
    // （非 billboard）组排在 billboard 组之前。Megascans 的 Billboard 贴图条目
    // 可能先于 Atlas 入库并拿到更小的 groupId，若直接按 groupId 排序，网格首个
    // 材质槽会被 Billboard 的 MI_Billboard_* 材质占用。其它 Asset Type 没有
    // billboard 角色，排序结果与原 GroupIds.Sort() 一致。
    GroupIds.Sort(
        [&SourceTextureMaterialRoleByGroup](const int32 A, const int32 B) {
          const bool bABillboard =
              SourceTextureMaterialRoleByGroup.FindRef(A).Equals(
                  TEXT("billboard"), ESearchCase::IgnoreCase);
          const bool bBBillboard =
              SourceTextureMaterialRoleByGroup.FindRef(B).Equals(
                  TEXT("billboard"), ESearchCase::IgnoreCase);
          if (bABillboard != bBBillboard) {
            return !bABillboard;
          }
          return A < B;
        });
    TArray<UMaterialInstanceConstant *> MaterialInstances;
    TArray<UMaterialInstanceConstant *> OpaqueMaterialInstances;
    // 与上面两个材质列表一一对应的材质组 ID：槽位指派按材质角色判定，不再用列表
    // 下标反推组 ID（Megascans 的 billboard 组会被 OPAQUE 变体整体剔除）。
    TArray<int32> MaterialGroupIds;
    TArray<int32> OpaqueMaterialGroupIds;
    // Zion 按最终槽位角色和风参数创建实例，组阶段只保存纹理输入。
    TMap<int32, FZionPlantMaterialInputs> ZionPlantInputsByGroup;
    TArray<int32> ZionPlantMaterialGroups;
    TMap<FString, UMaterialInstanceConstant *> ZionPlantSlotInstances;
    TMap<FString, FString> ZionPlantNamesByIdentity;
    TSet<FName> ZionPlantUsedMaterialNames;
    const bool bUseZionSlotMaterials = bNamedZionPlant ||
        (AssetType == TEXT("3dplant") && !bMicroPlant && (!ZionPlantParentMaterialPath.IsEmpty() || bHasZionNativeWind));
    // A material group uses the median original LOD0 height. A pure Opaque
    // job must use the same source measurements as its masked counterpart.
    TMap<UStaticMesh*,UStaticMesh*> PreloadedWindSources;
    TMap<UStaticMesh*,FString> WindReferenceFiles;
    TMap<FString,float> HeightBySource;
    if (PlantProfile.SyntheticWind != EPlantSyntheticWind::None) {
      for (UStaticMesh* Mesh : ImportedMeshes) {
        if (!Mesh) continue;
        if (Staging.Targets.Contains(Mesh) && !Dependencies.bOverwriteMeshes && !Dependencies.bOverwriteMaterials) continue;
        const FString Key = VariantKeyByMesh.FindRef(Mesh);
        FString SourceFile = SourceFileByMesh.FindRef(Mesh);
        const bool bCut = IsOpaqueModelVariantKey(Key) || OpaqueModelVariantKeys.Contains(NormalizeModelVariantKey(Key));
        float Height = Mesh->GetBoundingBox().GetSize().Z;
        FString LayerName, Original;
        const auto Source = GetZionWindObject(LayerSources,*Key);
        if (Source) {
          Source->TryGetStringField(TEXT("name"),LayerName);
          Source->TryGetStringField(TEXT("original"),Original);
        }
        if (bCut) {
          if (Original.IsEmpty() && WindOriginals) WindOriginals->TryGetStringField(Key,Original);
          if (Original.IsEmpty()) Original = ResolveOpaquePlantWindReferenceFile(SourceFile);
          WindReferenceFiles.Add(Mesh,Original);
        }
        const auto Variant = GetZionWindObject(LayerVariants,*LayerName);
        const auto Frame = GetZionWindObject(Variant,TEXT("frame"));
        const TArray<TSharedPtr<FJsonValue>>* Size = nullptr;
        double Z = 0.;
        if (Frame && Frame->TryGetArrayField(TEXT("sizeCm"),Size) && Size->Num()==3 &&
            (*Size)[2]->TryGetNumber(Z) && FMath::IsFinite(Z) && Z > KINDA_SMALL_NUMBER) {
          Height = float(Z);
          SourceFile = Original;
        } else if ((!Staging.Targets.Contains(Mesh) || Dependencies.bOverwriteMeshes) && bCut && !Original.IsEmpty() && (!LayerSources || Variant)) {
          UStaticMesh* Base = ImportStaticMeshAsset(AssetToolsModule, Original, Dependencies.bSelective ? Staging.GetFolder() : AssetFolder,
              FString::Printf(TEXT("TEMP_WINDCARDS_%s"),*Mesh->GetName()),Variant.IsValid() && PlantProfile.bNanite);
          PreloadedWindSources.Add(Mesh,Base);
          if (Base) {
            Height = Base->GetBoundingBox().GetSize().Z;
            SourceFile = Original;
          }
        }
        if (Height > KINDA_SMALL_NUMBER) HeightBySource.Add(SourceFile,Height);
      }
    }
    TArray<float> Heights;
    HeightBySource.GenerateValueArray(Heights);
    Heights.Sort();
    const int32 Count = Heights.Num();
    const float PlantHeightCm = Count ? (Heights[(Count - 1) / 2] + Heights[Count / 2]) * 0.5f : 0.f;
    const bool bSyntheticTreeSlots = (PlantProfile.SyntheticWind == EPlantSyntheticWind::Tree ||
                                     PlantProfile.SyntheticWind == EPlantSyntheticWind::Palm) &&
        (ZionPlantParentMaterialPath.IsEmpty() || ZionPlantParentMaterialPath == ResolveTreeWindParent(FString(), FString(), nullptr));
    const TArray<TSharedPtr<FJsonValue>> *NativeWindMaterials = nullptr;
    const bool bRequiresWindSlotMatch = bHasZionNativeWind &&
        NativePlantWind->TryGetArrayField(TEXT("materials"), NativeWindMaterials) &&
        NativeWindMaterials && NativeWindMaterials->Num() > 0;
    bool bHasOpaqueModelVariant = !OpaqueModelVariantKeys.IsEmpty();
    for (const TPair<UStaticMesh *, FString> &VariantPair : VariantKeyByMesh) {
      if (bHasOpaqueModelVariant) {
        break;
      }
      if (IsOpaqueModelVariantKey(VariantPair.Value)) {
        bHasOpaqueModelVariant = true;
      }
    }
    for (const int32 GroupId : GroupIds) {
      TGuardValue<bool> GroupCreation(Dependencies.bCreateMissing,
          Dependencies.bCreateMissing && (!bReadNamedDependencies || NewMeshGroups.Contains(GroupId)));
      if ((bNamedZionPlant || bNamedZion3D) && !ReferencedNamedGroups.Contains(GroupId)) continue;
      auto* MaskConfig = (!Dependencies.bSelective || Dependencies.bOverwriteMaterials || Dependencies.bCreateMissing)
          ? MaskConfigs.Find(GroupId) : nullptr;
      if (MaskConfig && !AssetHiveMaskMaterials::MeasureTiling(*MaskConfig, ImportedMeshes, NamedGroupsByMesh, GroupId, GroupIds.Num(), FailureMessage)) {
        GAssetHiveImportFailed = true;
        continue;
      }
      if (bNamedZion3D) {
        if (!ReferencedNamedGroups.Contains(GroupId)) continue;
        if (const FSharedZion3DMaterial* Existing = SharedZion3DMaterials.Find(NamedMaterialCacheKeys.FindRef(GroupId))) {
          if (MaskConfig && !AssetHiveMaskMaterials::MatchesTiling(*MaskConfig, Existing->Instance)) {
            GAssetHiveImportFailed = true;
            FailureMessage = TEXT("复用 Mask 材质的模型 UV 密度不同，无法共用自动 Tiling：") + NamedMaterialNames.FindRef(GroupId);
            continue;
          }
          MaterialInstances.Add(Existing->Instance);
          MaterialGroupIds.Add(GroupId);
          continue;
        }
      }
      const FString* BoundOwner = NamedOwnerFolders.Find(GroupId);
      const FString& GroupAssetFolder = BoundOwner ? *BoundOwner : AssetFolder;
      const FString GroupMaterialFolder = BoundOwner ? *BoundOwner / FPaths::GetCleanFilename(MaterialFolder) : MaterialFolder;
      const FString MaterialRole = SourceTextureMaterialRoleByGroup.FindRef(GroupId).ToLower();
      if (bSuppressBillboardExport &&
          MaterialRole.Equals(TEXT("billboard"), ESearchCase::IgnoreCase)) {
        continue;
      }
      const TMap<FString, UTexture *> &TextureBySlot =
          TextureBySlotByGroup.FindOrAdd(GroupId);
      const TMap<FString, FString> &SourceTextureBySlot =
          SourceTextureBySlotByGroup.FindOrAdd(GroupId);
      const FString GroupStem =
          GroupIds.Num() > 1
              ? FString::Printf(TEXT("%s_%03d"), *AssetStem, GroupId)
              : AssetStem;
      UMaterialInstanceConstant *MaterialInstance = nullptr;
      UMaterialInstanceConstant *OpaqueMaterialInstance = nullptr;
      if (bIsHdri) {
        continue;
      } else if (bIsDecal) {
        SetStageProgress(
            static_cast<float>(FMath::Clamp(AssetBaseProgress + 25, 0, 99)),
            FString::Printf(TEXT("创建 Decal 材质实例: %s"), *AssetName), false);
        MaterialInstance = CreateDecalMaterialInstance(
            MaterialFolder, AssetStem,
            TextureBySlot.FindRef(TEXT("albedo")),
            TextureBySlot.FindRef(TEXT("normal")),
            TextureBySlot.FindRef(TEXT("opacity")),
            TextureBySlot.FindRef(TEXT("orm")),
            TextureBySlot.FindRef(TEXT("displacement")),
            DecalParentMode);
			} else if (bSurface3DMaterial) {
				MaterialInstance = CreateEnvironmentAssetMaterialInstance(
						MaterialFolder, WithSurfaceResolutionSuffix(UAssetHiveSettings::GetSurfaceMaterialName(AssetStem, GroupId), SurfaceResolution),
						EnvironmentProfile, TextureBySlot.FindRef(TEXT("albedo")),
						TextureBySlot.FindRef(TEXT("normal")), TextureBySlot.FindRef(TEXT("orm")), nullptr,
						TextureBySlot.FindRef(TEXT("opacity")), TextureBySlot.FindRef(TEXT("emissive")),
						TextureBySlot.Contains(TEXT("opacity")), &Dependencies);
      } else if (bIsSurface) {
        MaterialInstance = CreateSurfaceMaterialInstance(
            MaterialFolder, AssetStem, GroupId,
            TextureBySlot.FindRef(TEXT("bcr")),
            TextureBySlot.FindRef(TEXT("normal")),
            TextureBySlot.FindRef(TEXT("ao")),
            TextureBySlot.FindRef(TEXT("metalness")),
            TextureBySlot.FindRef(TEXT("emissive")), SurfaceBaseTiling, SurfaceResolution);
      } else if (bUsesObjectMaterial) {
        SetStageProgress(
            static_cast<float>(FMath::Clamp(AssetBaseProgress + 25, 0, 99)),
            FString::Printf(TEXT("Composite Textures: %s"), *AssetName), false);

        auto Resolve3DSourceTexture = [&](const TCHAR *SlotName) -> UTexture2D * {
          const FString SlotKey(SlotName);
          UTexture2D *ImportedTexture =
              Cast<UTexture2D>(TextureBySlot.FindRef(SlotKey));
          if (ImportedTexture) {
            return ImportedTexture;
          }
          if ((!Dependencies.bSelective || Dependencies.bOverwriteTextures || Dependencies.bCreateMissing) &&
              SourceTextureBySlot.Contains(SlotKey)) {
            return FImageUtils::ImportFileAsTexture2D(
                SourceTextureBySlot[SlotKey]);
          }
          return nullptr;
        };

        UTexture2D *ORMTexture =
            Cast<UTexture2D>(TextureBySlot.FindRef(TEXT("orm")));
        if (!ORMTexture) {
          UTexture2D *AOTexture = Resolve3DSourceTexture(TEXT("ao"));
          UTexture2D *RoughnessTexture =
              Resolve3DSourceTexture(TEXT("roughness"));
          UTexture2D *MetallicTexture =
              Resolve3DSourceTexture(TEXT("metalness"));
          if (AOTexture || RoughnessTexture || MetallicTexture) {
            const FString ORMGroup =
                GroupIds.Num() > 1
                    ? FString::Printf(TEXT("_G%03d"), GroupId)
                    : FString();
            FString ORMAssetName = bNamedZion3D
                ? FString::Printf(TEXT("T_%s_ORM"), *NamedOutputStem(GroupId))
                : FString::Printf(
                TEXT("T_%s_%s%s_ORM"), *EnvironmentStem,
                *PrimaryModelVariantKey, *ORMGroup);
            FString ORMFolder = GroupAssetFolder;
            if (bUsesZionFolders && !FPackageName::DoesPackageExist(ORMFolder / ORMAssetName)) {
              ORMFolder /= TEXT("Tex");
              ORMAssetName = ZionTextureName(ORMFolder, ORMAssetName, TEXT("orm"), EnvironmentProfile, TEXT("2K"));
            }
            if (!Dependencies.Reuse(ORMFolder, ORMAssetName, ORMTexture)) {
              ORMTexture = CreatePackedORMTexture(
                  ORMFolder, ORMAssetName, AOTexture, RoughnessTexture, MetallicTexture,
                  Cast<UTexture2D>(TextureBySlot.FindRef(TEXT("albedo"))),
                  Cast<UTexture2D>(TextureBySlot.FindRef(TEXT("normal"))));
            }
          }
        }
        if (ORMTexture && !Dependencies.Kept.Contains(ORMTexture)) {
          Apply3DAssetTexturePreset(ORMTexture, TEXT("orm"),
                                    EnvironmentProfile, bUseVT);
        }

        UTexture2D *MegaMaskTexture = Resolve3DSourceTexture(TEXT("mask"));
        UTexture2D *OpacityTexture = Resolve3DSourceTexture(TEXT("opacity"));
        const bool bMasked = OpacityTexture != nullptr;
        const FString MaterialName = bNamedZion3D
            ? TEXT("MI_") + NamedOutputStem(GroupId)
            : BuildEnvironmentAssetMaterialName(
            EnvironmentStem, GroupId, GroupIds.Num() > 1,
            PrimaryModelVariantKey);
        MaterialInstance = CreateEnvironmentAssetMaterialInstance(
            GroupMaterialFolder, MaterialName, EnvironmentProfile,
            TextureBySlot.FindRef(TEXT("albedo")),
            TextureBySlot.FindRef(TEXT("normal")), ORMTexture, MegaMaskTexture,
            OpacityTexture, TextureBySlot.FindRef(TEXT("emissive")), bMasked, &Dependencies,
            bIsAtlas ? FName(TEXT("OpacityMask_VT")) : NAME_None,
            MaskConfig, TextureBySlot.FindRef(TEXT("uv2ao")));
      } else {
        if (AssetType == TEXT("3dplant")) {
          FString MaterialIdentifier = PlantObjectIdentifier;
          if (BoundOwner) {
            MaterialIdentifier = FPaths::GetCleanFilename(*BoundOwner);
            if (bOpaquePlantSet) MaterialIdentifier.RemoveFromEnd(TEXT("_Op"));
          }
          const FString PlantMaterialStem = BuildPlantMaterialStem(MaterialIdentifier,
              NamedMaterialNames.FindRef(GroupId), GroupId,
              bNamedZionPlant ? ReferencedNamedGroups.Num() > 1 : GroupIds.Num() > 1);
          if (bNamedZionPlant) {
            if (const auto *Shared = SharedZionPlantTextureInputs.Find(NamedMaterialCacheKeys.FindRef(GroupId))) {
              auto Inputs = *Shared;
              Inputs.MaterialStem = PlantMaterialStem;
              Inputs.InstanceFolder = GroupMaterialFolder;
              ZionPlantInputsByGroup.Add(GroupId, MoveTemp(Inputs));
              ZionPlantMaterialGroups.Add(GroupId);
              UE_LOG(LogTemp, Display, TEXT("AssetHive: %s 复用植被纹理套组 %s"), *AssetName, *PlantMaterialStem);
              continue;
            }
          }
          SetStageProgress(
              static_cast<float>(FMath::Clamp(AssetBaseProgress + 22, 0, 99)),
              FString::Printf(TEXT("合成 Albedo+Opacity 贴图: %s"),
                              *AssetName), false);
          auto ImportPlantSource = [&SourceTextureBySlot](
                                       const TCHAR *SlotKey) -> UTexture2D * {
            return SourceTextureBySlot.Contains(SlotKey)
                       ? FImageUtils::ImportFileAsTexture2D(
                             SourceTextureBySlot[SlotKey])
                       : nullptr;
          };
          const FString* BoundTexFolder = PlantTextureFolders.Find(GroupId);
          const FString GroupTextureFolder = BoundTexFolder ? *BoundTexFolder : (BoundOwner ? *BoundOwner / TEXT("Tex") : TextureFolder);
          const FString* BoundTexStem = PlantTextureStems.Find(GroupId);
          const FString& TextureStem = BoundTexStem ? *BoundTexStem : PlantMaterialStem;
          auto PlantTexture = [&](const TCHAR* Suffix, const FString& File, EPlantTextureKind Kind) -> UTexture2D* {
            if (File.IsEmpty()) return nullptr;
            const FString Name = FString::Printf(TEXT("T_%s_%s"), *TextureStem, Suffix);
            UTexture2D* Existing = nullptr;
            if (Dependencies.Reuse(GroupTextureFolder, Name, Existing)) return Existing;
            FPlantAssetProfile TextureProfile = PlantProfile;
            TextureProfile.TextureMaxSize = PlantTextureLimit(
                PlantProfile, Kind, NamedMaterialNames.FindRef(GroupId), MaterialRole);
            return CreatePlantTextureAsset(GroupTextureFolder, Name, FImageUtils::ImportFileAsTexture2D(File), Kind, TextureProfile, bUseVT);
          };

          // md §5.2：植被贴图按 Diffuse（albedo 代用，D）/ Normal（N）/
          // ORM / OpacityMasked（O，masked 资产）分张导出，类型用缩写。
          UTexture2D *DiffuseTexture = PlantTexture(TEXT("D"), SourceTextureBySlot.FindRef(TEXT("albedo")), EPlantTextureKind::Diffuse);

          SetStageProgress(
              static_cast<float>(FMath::Clamp(AssetBaseProgress + 24, 0, 99)),
              FString::Printf(TEXT("导出 Normal 贴图: %s"), *AssetName), false);
          UTexture2D *NormalTexture = PlantTexture(TEXT("N"), SourceTextureBySlot.FindRef(TEXT("normal")), EPlantTextureKind::Normal);

          UTexture2D *ORMTexture = nullptr;
          if (SourceTextureBySlot.Contains(TEXT("orm"))) {
            ORMTexture = PlantTexture(TEXT("ORM"), SourceTextureBySlot.FindRef(TEXT("orm")), EPlantTextureKind::ORM);
          } else {
            const FString Name = FString::Printf(TEXT("T_%s_ORM"), *TextureStem);
            if ((SourceTextureBySlot.Contains(TEXT("ao")) || SourceTextureBySlot.Contains(TEXT("roughness")) ||
                 SourceTextureBySlot.Contains(TEXT("metalness"))) && !Dependencies.Reuse(GroupTextureFolder, Name, ORMTexture)) {
              ORMTexture = CreatePackedORMTexture(GroupTextureFolder, Name, ImportPlantSource(TEXT("ao")), ImportPlantSource(TEXT("roughness")),
                  ImportPlantSource(TEXT("metalness")), DiffuseTexture, NormalTexture);
              if (ORMTexture) {
                ORMTexture->PreEditChange(nullptr);
                FPlantAssetProfile PackedProfile = PlantProfile;
                PackedProfile.TextureMaxSize = PlantTextureLimit(
                    PlantProfile, EPlantTextureKind::ORM, FString(), MaterialRole);
                ApplyPlantTexturePreset(ORMTexture, EPlantTextureKind::ORM, PackedProfile, bUseVT);
                ORMTexture->PostEditChange();
                ORMTexture->MarkPackageDirty();
                ForceTextureDataReady(ORMTexture);
                FinalizeImportedAsset(ORMTexture);
              }
            }
          }

          UTexture2D *OpacityMaskTexture = nullptr;
          const bool bOpacityInDiffuseAlpha = DiffuseTexture && DiffuseAlphaGroups.Contains(GroupId);
          if (!bOpacityInDiffuseAlpha && SourceTextureBySlot.Contains(TEXT("opacity"))) {
            OpacityMaskTexture = PlantTexture(TEXT("O"), SourceTextureBySlot.FindRef(TEXT("opacity")), EPlantTextureKind::OpacityMasked);
          }

          // SSC（SubsurfaceColor）：Megascans 植被的 Translucency（T）贴图，
          // 导出 Job 用 subsurfacecolor 槽位传递，旧 Job 保留 translucency 兜底。
          FString SubsurfaceSourcePath =
              SourceTextureBySlot.FindRef(TEXT("subsurfacecolor"));
          if (SubsurfaceSourcePath.IsEmpty()) {
            SubsurfaceSourcePath =
                SourceTextureBySlot.FindRef(TEXT("translucency"));
          }
          UTexture2D *SubsurfaceTexture = nullptr;
          if (!SubsurfaceSourcePath.IsEmpty()) {
            SubsurfaceTexture = PlantTexture(TEXT("SSC"), SubsurfaceSourcePath, EPlantTextureKind::SubsurfaceColor);
          }

          SetStageProgress(
              static_cast<float>(FMath::Clamp(AssetBaseProgress + 26, 0, 99)),
              FString::Printf(TEXT("创建植被材质实例: %s"), *AssetName), false);
          // Billboard 共用该类的 Shared 预设，由独立实例关闭局部层级。
          const EPlantSyntheticWind PlantWindStyle = PlantProfile.SyntheticWind;
          if (PlantWindStyle != EPlantSyntheticWind::None || !ZionPlantParentMaterialPath.IsEmpty()) {
            MatchPlantWindTextureStreaming({DiffuseTexture, NormalTexture, ORMTexture, SubsurfaceTexture, OpacityMaskTexture},
                                          Dependencies.Kept);
          }
          {
            FZionPlantMaterialInputs Inputs;
            Inputs.MaterialStem = PlantMaterialStem;
            Inputs.InstanceFolder = GroupMaterialFolder;
            Inputs.ParentPath = ZionPlantParentMaterialPath;
            Inputs.Diffuse = DiffuseTexture;
            Inputs.Normal = NormalTexture;
            Inputs.ORM = ORMTexture;
            Inputs.Opacity = OpacityMaskTexture;
            Inputs.bOpacityInDiffuseAlpha = bOpacityInDiffuseAlpha;
            Inputs.Subsurface = SubsurfaceTexture;
            Inputs.MaterialRole = MaterialRole;
            Inputs.bUseVT = bUseVT;
            Inputs.WindStyle = PlantWindStyle;
            const bool bCompleteExistingSet = !SourceTextureBySlot.IsEmpty() &&
                (!SourceTextureBySlot.Contains(TEXT("albedo")) || DiffuseTexture) &&
                (!SourceTextureBySlot.Contains(TEXT("normal")) || NormalTexture) &&
                (!SourceTextureBySlot.Contains(TEXT("orm")) || ORMTexture) &&
                (SubsurfaceSourcePath.IsEmpty() || SubsurfaceTexture) &&
                (!SourceTextureBySlot.Contains(TEXT("opacity")) || bOpacityInDiffuseAlpha || OpacityMaskTexture);
            if (bNamedZionPlant && (Dependencies.bCreateMissing || bCompleteExistingSet)) {
              const FString CacheKey = NamedMaterialCacheKeys.FindRef(GroupId);
              SharedZionPlantTextureInputs.Add(CacheKey, Inputs);
              auto &Shared = SharedZion3DMaterials.FindOrAdd(CacheKey);
              Shared.Signature = NamedMaterialSignatures.FindRef(GroupId);
              Shared.ParentType = NamedParentType;
              Shared.Textures = TextureBySlotByGroup.FindRef(GroupId);
            }
            ZionPlantInputsByGroup.Add(GroupId, MoveTemp(Inputs));
            ZionPlantMaterialGroups.Add(GroupId);
          }
          if (!bSyntheticTreeSlots && !bUseZionSlotMaterials && bHasMaskedModelVariant &&
              !MaterialRole.Equals(TEXT("billboard"), ESearchCase::IgnoreCase)) {
            MaterialInstance = CreatePlantMaterialInstance(
                GroupMaterialFolder, PlantMaterialStem, DiffuseTexture, NormalTexture,
                ORMTexture, OpacityMaskTexture, SubsurfaceTexture, MaterialRole,
                bUseVT, /*bOpaque=*/false, PlantWindStyle,
                ZionPlantParentMaterialPath, bIsZionAsset, PlantHeightCm,LayerSource.Get(),DecodeBounds,
                bNaniteMasked || !NaniteMaskedModelVariantKeys.IsEmpty(), false, bOpacityInDiffuseAlpha, &Dependencies);
          }
          // md §5.2：OPAQUE 裁切变体不创建 billboard 材质实例。
          if (bHasOpaqueModelVariant && !bSyntheticTreeSlots && !bUseZionSlotMaterials &&
              !MaterialRole.Equals(TEXT("billboard"), ESearchCase::IgnoreCase)) {
            // 勾选不透明剪切 + 合成风时，裁切变体的材质同样使用 ST 风母材质
            // （CreatePlantMaterialInstance 内部保持 Blend=Opaque 覆盖）。
            OpaqueMaterialInstance = CreatePlantMaterialInstance(
                GroupMaterialFolder, PlantMaterialStem, DiffuseTexture, NormalTexture,
                ORMTexture, nullptr, SubsurfaceTexture, MaterialRole, bUseVT,
                /*bOpaque=*/true, PlantWindStyle, ZionPlantParentMaterialPath,
                bIsZionAsset, PlantHeightCm,LayerSource.Get(),DecodeBounds, false, false, false, &Dependencies);
          }
        } else {
          SetStageProgress(
              static_cast<float>(FMath::Clamp(AssetBaseProgress + 25, 0, 99)),
              FString::Printf(TEXT("Composite Textures: %s"), *AssetName), false);
          UTexture2D *MaskTexture =
              Cast<UTexture2D>(TextureBySlot.FindRef(TEXT("mask")));
          if (MaskTexture) {
            // The import loop already applies these mask settings. Do not
            // restart its build immediately before creating the material.
            FinalizeImportedAsset(MaskTexture);
          } else {
            UTexture2D *AOSourceTexture =
                SourceTextureBySlot.Contains(TEXT("ao"))
                    ? FImageUtils::ImportFileAsTexture2D(
                          SourceTextureBySlot[TEXT("ao")])
                    : nullptr;
            UTexture2D *RoughnessSourceTexture =
                SourceTextureBySlot.Contains(TEXT("roughness"))
                    ? FImageUtils::ImportFileAsTexture2D(
                          SourceTextureBySlot[TEXT("roughness")])
                    : nullptr;
            UTexture2D *DisplacementSourceTexture =
                SourceTextureBySlot.Contains(TEXT("displacement"))
                    ? FImageUtils::ImportFileAsTexture2D(
                          SourceTextureBySlot[TEXT("displacement")])
                    : nullptr;
            UTexture2D *MaskSourceTexture =
                SourceTextureBySlot.Contains(TEXT("mask"))
                    ? FImageUtils::ImportFileAsTexture2D(
                          SourceTextureBySlot[TEXT("mask")])
                    : nullptr;
            UTexture2D *AOTexture =
                AOSourceTexture ? AOSourceTexture : MaskSourceTexture;
            UTexture2D *RoughnessTexture = RoughnessSourceTexture
                                               ? RoughnessSourceTexture
                                               : MaskSourceTexture;
            UTexture2D *DisplacementTexture = DisplacementSourceTexture
                                                  ? DisplacementSourceTexture
                                                  : MaskSourceTexture;
            const int32 AOChannel =
                AOSourceTexture ? 0 : (MaskSourceTexture ? 0 : 0);
            const int32 RoughnessChannel =
                RoughnessSourceTexture ? 0 : (MaskSourceTexture ? 1 : 0);
            const int32 DisplacementChannel =
                DisplacementSourceTexture ? 0 : (MaskSourceTexture ? 2 : 0);
            MaskTexture = CreatePackedMaskTexture(
                AssetFolder, FString::Printf(TEXT("T_%s_M"), *GroupStem),
                AOTexture, AOChannel, RoughnessTexture,
                RoughnessChannel, DisplacementTexture, DisplacementChannel,
                nullptr, 0,
                Cast<UTexture2D>(TextureBySlot.FindRef(TEXT("albedo"))),
                Cast<UTexture2D>(TextureBySlot.FindRef(TEXT("normal"))));
          }
          MaterialInstance = CreateAssetMaterialInstance(
              AssetFolder, GroupStem, TextureBySlot.FindRef(TEXT("albedo")),
              TextureBySlot.FindRef(TEXT("normal")), MaskTexture,
              TextureBySlot.FindRef(TEXT("fuzz")), bUseVT);
        }
      }
      if (MaterialInstance) {
        MaterialInstances.Add(MaterialInstance);
        MaterialGroupIds.Add(GroupId);
        if (bNamedZion3D) {
          FSharedZion3DMaterial& Shared = SharedZion3DMaterials.FindOrAdd(NamedMaterialCacheKeys.FindRef(GroupId));
          Shared.Signature = NamedMaterialSignatures.FindRef(GroupId);
          Shared.ParentType = EnvironmentProfile.TypeKey;
          Shared.Instance = MaterialInstance;
          Shared.Textures = TextureBySlotByGroup.FindRef(GroupId);
        }
      }
      if (OpaqueMaterialInstance) {
        OpaqueMaterialInstances.Add(OpaqueMaterialInstance);
        OpaqueMaterialGroupIds.Add(GroupId);
      }
    }
    if (bNamedZionPlant) {
      ImportedMeshes.Remove(nullptr);
      ImportedMeshes.StableSort([](const UStaticMesh &A, const UStaticMesh &B) {
        return AssetHiveZionPlantReuse::NaturalLess(A.GetName(), B.GetName());
      });
    }
    for (UStaticMesh *StaticMesh : ImportedMeshes) {
      if (!StaticMesh) {
        continue;
      }
      UStaticMesh* ReimportTarget = Staging.Targets.FindRef(StaticMesh);
      const bool bWriteMesh = !ReimportTarget || Dependencies.bOverwriteMeshes;
      if (!bWriteMesh && !Dependencies.bOverwriteMaterials) continue;
      const FString MeshIdentity = (ReimportTarget ? ReimportTarget : StaticMesh)->GetPathName();
      TGuardValue<bool> MeshCreation(Dependencies.bCreateMissing, Dependencies.bCreateMissing && !ReimportTarget);
      // Reimport can preserve custom source LODs from an earlier Masked + LOD export.
      const FString MeshVariantKey = VariantKeyByMesh.FindRef(StaticMesh);
      const bool bMeshNaniteMasked = bNaniteMasked || NaniteMaskedModelVariantKeys.Contains(NormalizeModelVariantKey(MeshVariantKey));
      if (bWriteMesh && (bMeshNaniteMasked || bSuppressBillboardExport) && AssetType == TEXT("3dplant") &&
          StaticMesh->GetNumSourceModels() > 1) StaticMesh->SetNumSourceModels(1);
      // Foliage/3D Plants intentionally do not participate in this rule.
      if (bWriteMesh && bIs3DAsset && FPaths::GetExtension(SourceFileByMesh.FindRef(StaticMesh))
                              .Equals(TEXT("fbx"), ESearchCase::IgnoreCase)) {
        const FString SourceFile = SourceFileByMesh.FindRef(StaticMesh);
        bool bHasSmoothingGroupLayer = false;
        if (const bool *Cached =
                FbxSmoothingGroupCache.Find(SourceFile)) {
          bHasSmoothingGroupLayer = *Cached;
        } else {
          bHasSmoothingGroupLayer = FbxHasSmoothingGroupLayer(SourceFile);
          FbxSmoothingGroupCache.Add(SourceFile, bHasSmoothingGroupLayer);
        }
        if (!bHasSmoothingGroupLayer) {
          FString SmoothingSummary;
          ApplyGeneratedSmoothingGroups(
              StaticMesh, UAssetHiveSettings::GetAsset3DMissingSmoothingAngle(),
              SmoothingSummary);
        }
      }
      // 合成 SpeedTree 风（导入时选择 grass/bush）：写 branch1（UV1/UV2）；Bush 额外
      // 把 branch2 重映射到 UV3。不透明裁切（_OPAQUE）网格的碎片远小于原始卡片，权重必须用
      // 同目录未裁切 FBX 的卡片参数推导——否则碎片内权重瞬间走完 0..1，整株被拉成条状。
      if (bWriteMesh && AssetType == TEXT("3dplant") &&
          PlantProfile.SyntheticWind != EPlantSyntheticWind::None) {
        const bool bWindBranch2 = HasSyntheticBranch2(PlantProfile.SyntheticWind);
        // Fern（蕨类）：每片叶一个风单元（近重合 core 合并 + 小叶归属）；Grass：frond 判定合并；Bush：不合并。
        const EPlantWindFrondMergeMode WindMergeMode = PlantWindMergeMode(PlantProfile.SyntheticWind);
        const FString WindMeshVariantKey = VariantKeyByMesh.FindRef(StaticMesh);
        TSharedPtr<FJsonObject> LayerVariant;
        FString LayerOriginal;
        TSet<int32> SharedOnlyWindLods;
        if (const auto *Lods = PlantLodsByVariant.Find(WindMeshVariantKey)) {
          for (const auto &Lod : *Lods) if (Lod.bBillboard) SharedOnlyWindLods.Add(Lod.LodIndex);
        }
        if (LayerSources) {
          const auto Source=GetZionWindObject(LayerSources,*WindMeshVariantKey);
          SharedOnlyWindLods.Append(GetSharedOnlyPlantLods(Source));
          FString Name;
          if (Source && Source->TryGetStringField(TEXT("name"),Name) && Source->TryGetStringField(TEXT("original"),LayerOriginal))
            LayerVariant=GetZionWindObject(LayerVariants,*Name);
          if (!LayerVariant) {
            UE_LOG(LogTemp,Error,TEXT("Missing hierarchy for %s"),*WindMeshVariantKey); GAssetHiveImportFailed=true; continue;
          }
        }
        const bool bOpaqueWindMesh =
            IsOpaqueModelVariantKey(WindMeshVariantKey) ||
            OpaqueModelVariantKeys.Contains(
                NormalizeModelVariantKey(WindMeshVariantKey));
        // 裁切网格的卡片参考一律按「单叶」粒度建立（Grass 在非裁切网格上仍按 frond 合并）：
        // UV1.y 相位与 UV2.g ripple 都按叶片锚点散列，卡片粒度 = 单叶时 _OPAQUE 与 masked
        // 两个变体的风动才一致；权重仍由 ApplySyntheticSpeedTreeWind 的 MergeMode 决定。
        const EPlantWindFrondMergeMode WindCardMergeMode =
            WindMergeMode == EPlantWindFrondMergeMode::FrondLike
                ? EPlantWindFrondMergeMode::None
                : WindMergeMode;
        FPlantWindCardReference WindCardReference;
        UStaticMesh *TempWindReferenceMesh = nullptr;
        if (bOpaqueWindMesh) {
          const FString WindSourceFile = SourceFileByMesh.FindRef(StaticMesh);
          const FString ReferenceFile = WindReferenceFiles.FindRef(StaticMesh);
          if (!ReferenceFile.IsEmpty()) {
            if (!PreloadedWindSources.RemoveAndCopyValue(StaticMesh,TempWindReferenceMesh)) {
              TempWindReferenceMesh = ImportStaticMeshAsset(AssetToolsModule, ReferenceFile, Dependencies.bSelective ? Staging.GetFolder() : AssetFolder,
                  FString::Printf(TEXT("TEMP_WINDCARDS_%s"), *StaticMesh->GetName()), LayerVariant.IsValid() && PlantProfile.bNanite);
            }
            if (!TempWindReferenceMesh) {
              UE_LOG(LogTemp, Warning,
                     TEXT("AssetHive import: %s 原始 FBX %s 导入失败，回退碎片级合成风"),
                     *StaticMesh->GetName(), *ReferenceFile);
            } else if (!BuildPlantWindCardReference(
                           TempWindReferenceMesh, LayerVariant ? EPlantWindFrondMergeMode::None : WindCardMergeMode,
                           WindCardReference, bWindBranch2, PlantProfile.SyntheticWind==EPlantSyntheticWind::Herb,LayerVariant.Get(),LayerDirectory)) {
              UE_LOG(LogTemp, Warning,
                     TEXT("AssetHive import: %s 无法从原始 FBX %s 推导卡片参数，回退碎片级合成风"),
                     *StaticMesh->GetName(), *ReferenceFile);
            } else if (!IsPlantWindCardReferenceScaleCompatible(*StaticMesh,
                                                               WindCardReference)) {
              UE_LOG(LogTemp, Warning,
                     TEXT("AssetHive import: %s 原始 FBX %s 与裁切网格尺度不一致（包围盒对角线 %.2f / %.2f cm），回退碎片级合成风"),
                     *StaticMesh->GetName(), *ReferenceFile,
                     WindCardReference.Surface.GetDiagonal(),
                     static_cast<float>(
                         StaticMesh->GetBoundingBox().GetSize().Size()));
              WindCardReference.Reset();
            }
          } else {
            UE_LOG(LogTemp, Warning,
                   TEXT("AssetHive import: %s 未找到同目录未裁切 FBX（%s），回退碎片级合成风"),
                   *StaticMesh->GetName(),
                   *FPaths::GetCleanFilename(WindSourceFile));
          }
        }
        if (LayerVariant && !bOpaqueWindMesh)
          BuildPlantWindCardReference(StaticMesh,EPlantWindFrondMergeMode::None,WindCardReference,false,false,LayerVariant.Get(),LayerDirectory);
        if (LayerVariant && !WindCardReference.IsValid()) {
          if (TempWindReferenceMesh) ObjectTools::DeleteSingleObject(TempWindReferenceMesh,false);
          UE_LOG(LogTemp,Error,TEXT("Cannot bind original geometry for %s"),*WindMeshVariantKey);
          GAssetHiveImportFailed=true; continue;
        }
        if (bOpaqueWindMesh && WindCardReference.IsValid()) {
          if (FMeshDescription *CutMeshDescription =
                  StaticMesh->GetMeshDescription(0)) {
            const float AppliedReferenceYaw =
                NormalizePlantWindCardReferenceYaw(*CutMeshDescription,
                                                   WindCardReference);
            if (!FMath::IsNearlyZero(AppliedReferenceYaw)) {
              UE_LOG(LogTemp, Warning,
                     TEXT("AssetHive import: %s ????? FBX ????????? %.0f?????????????? UV0 ??????????"),
                     *StaticMesh->GetName(), AppliedReferenceYaw);
            }
          }
        }
        bool bAssetUsesBranch2;
        if (LayerSource && LayerSource->TryGetBoolField(TEXT("hasSecondary"),bAssetUsesBranch2))
          WindCardReference.bAssetUsesBranch2 = bAssetUsesBranch2;
        FString WindSummary;
        if (!ApplySyntheticSpeedTreeWind(
                StaticMesh, PlantProfile.SyntheticWind,
                WindCardReference.IsValid() ? &WindCardReference : nullptr,
                WindSummary, DecodeBounds, bOpaqueWindMesh, &SharedOnlyWindLods)) {
          GAssetHiveImportFailed = true;
          UE_LOG(LogTemp, Error,
                 TEXT("AssetHive import: %s 合成 SpeedTree 风数据写入失败（无可用 LOD）"),
                 *StaticMesh->GetName());
        }
        if (TempWindReferenceMesh) {
          ObjectTools::DeleteSingleObject(TempWindReferenceMesh,
                                          /*bPerformReferenceCheck=*/false);
        }
      }
      SetStageProgress(static_cast<float>(FMath::Clamp(AssetBaseProgress + 30, 0, 99)),
          FString::Printf(TEXT("配置 Nanite 和材质: %s"), *StaticMesh->GetName()));
      // SetMaterial calls Pre/PostEditChange and rebuilds the mesh for EVERY slot.
      // Perform one balanced edit so a high-poly mesh is only rebuilt once here.
      if (bWriteMesh) StaticMesh->PreEditChange(nullptr);
      // Cut _OPAQUE variants use the opaque material set of the same group.
      // The library export flags them on the variant entry instead of the key.
      // 面数档同样按变体判定：裁切变体走裁切档（见 ResolveOpaquePlantTriangleBudget）。
      const bool bOpaqueMesh =
          IsOpaqueModelVariantKey(MeshVariantKey) ||
          OpaqueModelVariantKeys.Contains(
              NormalizeModelVariantKey(MeshVariantKey));
      // 3D 资产减面（2026-10-29 修订）：
      //   第一轮：分类固定档（Props 15 万 / Kits、MEGA、Destructible 10 万）；
      //   第二轮：Dressing 绝对兜底 —— 无论第一轮结果如何，3D 资产都要再走一遍
      //           Dressing 上限检查（≥5m 55 万、否则 30 万），只降不升。
      if (bWriteMesh && bIsModelAsset) {
        for (int32 Index = 0; Index < StaticMesh->GetNumSourceModels(); ++Index) {
          StaticMesh->GetSourceModel(Index).BuildSettings.bGenerateLightmapUVs = false;
        }
      }
      if (bWriteMesh && bIs3DAsset && !bTempAsset) {
        FString TriangleBudgetSummary;
        if (bScanSourceAsset || FixedTriangleBudget > 0) {
          ApplyNaniteTriangleBudget(StaticMesh, TriangleBudgetSummary,
                                    FixedTriangleBudget);
        }
        FString DressingClampSummary;
        ClampNaniteDressingBudget(StaticMesh, DressingClampSummary);
      }
      if (bWriteMesh && AssetType == TEXT("3dplant")) {
        const int32 PlantTriangleBudget = bOpaqueMesh
            ? ResolveOpaquePlantTriangleBudget(PlantProfile, OpaqueFaceBudgetOverride)
            : PlantProfile.MaxLOD0Triangles;
        if (PlantProfile.bNanite && PlantTriangleBudget > 0) {
          FString PlantBudgetSummary;
          ApplyPlantNaniteTriangleBudget(StaticMesh, PlantTriangleBudget,
                                         PlantBudgetSummary);
        }
        FMeshNaniteSettings *NaniteSettings =
            GetMutableNaniteSettings(StaticMesh);
        NaniteSettings->bEnabled = !bTempAsset && (PlantProfile.bNanite || bMeshNaniteMasked);
        NaniteSettings->ShapePreservation =
            ENaniteShapePreservation::PreserveArea;
        // 原生或合成风动 UV 可能承载编码数据，需要避免 UV 插值和半精度量化。
        if (bIsZionAsset ||
            PlantProfile.SyntheticWind != EPlantSyntheticWind::None) {
          NaniteSettings->bLerpUVs = false;
          for (int32 LodIndex = 0; LodIndex < StaticMesh->GetNumSourceModels();
               ++LodIndex) {
            StaticMesh->GetSourceModel(LodIndex)
                .BuildSettings.bUseFullPrecisionUVs = true;
          }
        }
      } else if (bWriteMesh) {
        GetMutableNaniteSettings(StaticMesh)->bEnabled = !bTempAsset;
      }
      if (ReimportTarget) {
        TSet<int32> BillboardLods = GetSharedOnlyPlantLods(GetZionWindObject(LayerSources, *MeshVariantKey));
        if (const auto* Lods = PlantLodsByVariant.Find(MeshVariantKey)) {
          for (const auto& Lod : *Lods) if (Lod.bBillboard) BillboardLods.Add(Lod.LodIndex);
        }
        if (bWriteMesh && !GAssetHiveImportFailed) {
          if (!ReplaceAssetHiveMeshGeometry(ReimportTarget, StaticMesh, SourceFileByMesh.FindRef(StaticMesh), BillboardLods)) {
            GAssetHiveImportFailed = true;
            FailureMessage = TEXT("网格没有可替换的 LOD0：") + MeshIdentity;
          } else if (bIs3DAsset) {
            Configure3DAssetCollision(ReimportTarget);
          } else {
            ConfigurePlantAssetCollision(ReimportTarget, PlantProfile);
          }
        }
        // Plant slot materials depend on the variant's wind and UV data.
        if ((!bUseZionSlotMaterials && !bSyntheticTreeSlots && !bNamedZionPlant) ||
            (!Dependencies.bOverwriteMaterials && !(bReadNamedDependencies && bNamedZionPlant)) || GAssetHiveImportFailed) {
          if (bWriteMesh) StaticMesh->PostEditChange();
          continue;
        }
      }
      TArray<FStaticMaterial> &Slots = StaticMesh->GetStaticMaterials();
      const bool bUseZionSlotsForMesh = bUseZionSlotMaterials || bSyntheticTreeSlots;
      const bool bUseOpaqueMaterialSet =
          OpaqueMaterialInstances.Num() > 0 &&
          (bOpaqueMesh || (MaterialInstances.Num() == 0 && !bUseZionSlotsForMesh));
      const TArray<UMaterialInstanceConstant *> &SourceMaterials =
          bUseOpaqueMaterialSet ? OpaqueMaterialInstances : MaterialInstances;
      const TArray<int32> &SourceMaterialGroupIds =
          bUseOpaqueMaterialSet ? OpaqueMaterialGroupIds : MaterialGroupIds;
      auto IsBillboardGroup = [&SourceTextureMaterialRoleByGroup](int32 GroupId) {
        return SourceTextureMaterialRoleByGroup.FindRef(GroupId)
            .Equals(TEXT("billboard"), ESearchCase::IgnoreCase);
      };

      // md §5.2（2026-09-30）：Megascans 导入的植被剪切出的 _OPAQUE 裁切网格不带
      // billboard 材质槽——billboard 组既不参与槽位指派，指派结束后引用该槽位的
      // section 会重映射回 Atlas 槽位，槽位本身再从网格材质列表里移除。
      TArray<int32> BillboardSlotIndexes;
      int32 AtlasSlotIndex = INDEX_NONE;
      const TSet<int32> *NamedBillboardSlots = NamedBillboardSlotsByMesh.Find(StaticMesh);
      for (int32 SlotIndex = 0; SlotIndex < Slots.Num(); ++SlotIndex) {
        UMaterialInterface *Existing = Slots[SlotIndex].MaterialInterface;
        if ((NamedBillboardSlots && NamedBillboardSlots->Contains(SlotIndex)) ||
            (Existing && PlantPackageMetadata(Existing->GetPackage()->GetMetaData()).GetValue(
             Existing, TEXT("AssetHivePlantMaterialRole")) == TEXT("billboard"))) {
          BillboardSlotIndexes.Add(SlotIndex);
        } else if (AtlasSlotIndex == INDEX_NONE) AtlasSlotIndex = SlotIndex;
      }
      if (!bNamedZionPlant && (bOpaqueMesh || bSuppressBillboardExport)) {
        for (int32 SlotIndex = 0;
             SlotIndex < Slots.Num() && SlotIndex < GroupIds.Num(); ++SlotIndex) {
          if (IsBillboardGroup(GroupIds[SlotIndex])) {
            BillboardSlotIndexes.AddUnique(SlotIndex);
          } else if (AtlasSlotIndex == INDEX_NONE) {
            AtlasSlotIndex = SlotIndex;
          }
        }
      }

      TArray<UMaterialInstanceConstant *> MeshMaterials;
      for (int32 MaterialIndex = 0; MaterialIndex < SourceMaterials.Num();
           ++MaterialIndex) {
        const int32 GroupId =
            SourceMaterialGroupIds.IsValidIndex(MaterialIndex)
                ? SourceMaterialGroupIds[MaterialIndex]
                : INDEX_NONE;
        if (GroupId != INDEX_NONE && IsBillboardGroup(GroupId)) {
          continue;
        }
        MeshMaterials.Add(SourceMaterials[MaterialIndex]);
      }
      if (MeshMaterials.Num() == 0) {
        MeshMaterials = SourceMaterials;
      }
      const bool bNativeMeshHasUV3 = bHasZionNativeWind && HasZionNativeUV3(StaticMesh);
      TArray<int32> AtlasMaterialGroups = ZionPlantMaterialGroups.FilterByPredicate(
          [&](int32 Group) { return !IsBillboardGroup(Group); });
      for (int32 Index = 0; Index < Slots.Num(); ++Index) {
        if (BillboardSlotIndexes.Contains(Index)) continue;
        UMaterialInstanceConstant *Material = nullptr;
        if (bNamedZion3D) {
          const TArray<int32>* Assignments = NamedGroupsByMesh.Find(StaticMesh);
          const int32 Group = Assignments && Assignments->IsValidIndex(Index) ? (*Assignments)[Index] : INDEX_NONE;
          const FSharedZion3DMaterial* Shared = SharedZion3DMaterials.Find(NamedMaterialCacheKeys.FindRef(Group));
          if (Shared) Material = Shared->Instance;
          if (!Material) {
            GAssetHiveImportFailed = true;
            FailureMessage = FString::Printf(TEXT("%s 材质槽 %s 的实例创建失败"),
                *StaticMesh->GetName(), *Slots[Index].MaterialSlotName.ToString());
          }
        } else if (bUseZionSlotsForMesh && (bNamedZionPlant || AtlasMaterialGroups.Num() > 0)) {
          const TArray<int32> *NamedAssignments = bNamedZionPlant ? NamedGroupsByMesh.Find(StaticMesh) : nullptr;
          const int32 GroupId = bNamedZionPlant
              ? (NamedAssignments && NamedAssignments->IsValidIndex(Index) ? (*NamedAssignments)[Index] : INDEX_NONE)
              : AtlasMaterialGroups[FMath::Min(Index, AtlasMaterialGroups.Num() - 1)];
          const auto *MatchedInputs = ZionPlantInputsByGroup.Find(GroupId);
          if (!MatchedInputs) {
            if (ReimportTarget) continue;
            GAssetHiveImportFailed = true;
            FailureMessage = FString::Printf(TEXT("%s 的材质槽 %s 缺少对应植被纹理套组"),
                *StaticMesh->GetName(), *Slots[Index].ImportedMaterialSlotName.ToString());
            continue;
          }
          const FZionPlantMaterialInputs &Inputs = *MatchedInputs;
          FString RoleSuffix;
          if (BillboardSlotIndexes.Contains(Index)) continue;
          const FString SlotName = Slots[Index].MaterialSlotName.ToString();
          const FString ImportedSlotName = Slots[Index].ImportedMaterialSlotName.ToString();
          FString ParentPath = bSyntheticTreeSlots
              ? (Inputs.WindStyle == EPlantSyntheticWind::Tree || Inputs.WindStyle == EPlantSyntheticWind::Palm
                  ? ResolveTreeWindParent(SlotName, ImportedSlotName, &RoleSuffix) : FString())
              : ResolveZionPlantParentMaterialPath(AssetType, AssetObject, SlotName, ImportedSlotName, &RoleSuffix);
          if (ParentPath.IsEmpty()) ParentPath = Inputs.ParentPath;
          int32 WindMaterialIndex = INDEX_NONE;
          bool bAmbiguousWind = false;
          const auto MaterialWind = bHasZionNativeWind
              ? FindZionNativeWindMaterial(NativePlantWind, Slots[Index],
                                           &WindMaterialIndex, &bAmbiguousWind)
              : TSharedPtr<FJsonObject>();
          const bool bApplyNativeWind = bHasZionNativeWind &&
              (!bRequiresWindSlotMatch || MaterialWind.IsValid());
          if (bHasZionNativeWind) {
            if (!bApplyNativeWind) {
              UE_LOG(LogTemp, Warning,
                     TEXT("AssetHive: %s 槽位 %s（原名 %s）的 Wind 条目%s；未套用其他槽位或公共风参数"),
                     *StaticMesh->GetName(), *Slots[Index].MaterialSlotName.ToString(),
                     *Slots[Index].ImportedMaterialSlotName.ToString(),
                     bAmbiguousWind ? TEXT("重名，无法唯一匹配") : TEXT("未匹配"));
            }
          }
          const FString RolePart = RoleSuffix.IsEmpty() ? FString() : TEXT("_") + RoleSuffix;
          bool bRemapDeclared = false;
          const bool bRemappedUV3Requested = bApplyNativeWind &&
              ResolveZionNativeUV3(NativePlantWind, MaterialWind, true, bRemapDeclared);
          const FString UV3Proof = bRemappedUV3Requested
              ? AssetHiveZionPlantReuse::RemapProof(NativePlantWind, MaterialWind, bNativeMeshHasUV3) : FString();
          const FString NativeParameters = bNamedZionPlant ? FString()
              : AssetHiveZionPlantReuse::WindKey(NativePlantWind, MaterialWind);
          const FString Scope = bNamedZionPlant ? NamedMaterialCacheKeys.FindRef(GroupId)
              : FString::Printf(TEXT("group:%d|wind:%d|unmatched:%d"), GroupId, WindMaterialIndex,
                  bHasZionNativeWind && !bApplyNativeWind ? Index : INDEX_NONE);
          const FString WindCompatibility = bNamedZionPlant && bApplyNativeWind ? FString()
              : FString::Printf(TEXT("%.17g|%.17g|%.17g|%.17g|%.17g|%.17g|%.17g|"),
                  PlantHeightCm, DecodeBounds.Min.X, DecodeBounds.Min.Y, DecodeBounds.Min.Z,
                  DecodeBounds.Max.X, DecodeBounds.Max.Y, DecodeBounds.Max.Z) +
              NativeParameters + TEXT("|") + AssetHiveZionPlantReuse::ObjectKey(LayerSource);
          const FString Compatibility = Scope + TEXT("|") + ParentPath + TEXT("|") + RoleSuffix + TEXT("|") + Inputs.MaterialRole +
              FString::Printf(TEXT("|%d|%d|%d|%d|%d|"),
                  bOpaqueMesh, bMeshNaniteMasked, Inputs.bUseVT, static_cast<int32>(Inputs.WindStyle), bApplyNativeWind) + WindCompatibility;
          // 原生风的普通参数由首个变体提供；UV3 缺失、解码不全或槽位未唯一匹配时仍按变体隔离。
          const bool bUnproven = (!bNamedZionPlant && NativeParameters.IsEmpty()) || (bHasZionNativeWind && !bApplyNativeWind);
          const FString InstanceKey = AssetHiveZionPlantReuse::InstanceKey(
              Compatibility, MeshIdentity, bRemappedUV3Requested || bUnproven,
              bUnproven ? FString() : UV3Proof);
          const FString CacheKey = InstanceKey;
          Material = bNamedZionPlant ? SharedZionPlantInstances.FindRef(CacheKey)
                                    : ZionPlantSlotInstances.FindRef(CacheKey);
          if (Material && bNamedZionPlant) {
            UE_LOG(LogTemp, Display, TEXT("AssetHive: %s 复用兼容植被材质 %s%s"), *StaticMesh->GetName(),
                *Material->GetPathName(), bRemappedUV3Requested ? TEXT("（UV3 解码一致，风参数沿用默认变体）") : TEXT(""));
          }
          if (!Material) {
            FString MaterialStem = Inputs.MaterialStem + RolePart;
            if (bRemappedUV3Requested && (!bNamedZionPlant || UV3Proof.IsEmpty())) {
              MaterialStem = Inputs.MaterialStem + TEXT("_") + MakeSafeObjectName(MeshVariantKey) + RolePart;
            }
            const FString MaterialName = ReserveZionPlantMaterialName(
                MaterialStem, InstanceKey,
                ZionPlantNamesByIdentity, ZionPlantUsedMaterialNames);
            Material = CreatePlantMaterialInstance(
                Inputs.InstanceFolder, MaterialName,
                Inputs.Diffuse, Inputs.Normal, Inputs.ORM,
                (bOpaqueMesh || (bSyntheticTreeSlots && !RoleSuffix.IsEmpty())) ? nullptr : Inputs.Opacity,
                Inputs.Subsurface, Inputs.MaterialRole, Inputs.bUseVT,
                bOpaqueMesh, Inputs.WindStyle, ParentPath,
                /*bAutoMasked=*/true, PlantHeightCm,LayerSource.Get(),DecodeBounds, bMeshNaniteMasked, false,
                Inputs.bOpacityInDiffuseAlpha && !(bSyntheticTreeSlots && !RoleSuffix.IsEmpty()), &Dependencies);
            if (Material) {
              if (bApplyNativeWind && !Dependencies.Kept.Contains(Material)) {
                ApplyZionNativeWindParameters(Material, NativePlantWind, MaterialWind,
                                               bNativeMeshHasUV3);
              }
              ZionPlantSlotInstances.Add(CacheKey, Material);
              if (bNamedZionPlant) SharedZionPlantInstances.Add(CacheKey, Material);
            }
          }
        } else if (MeshMaterials.Num() > 0) {
          Material = MeshMaterials[FMath::Min(Index, MeshMaterials.Num() - 1)];
        }
        if (!Material || ReimportTarget) continue;
        Slots[Index].MaterialInterface = Material;
        if (Slots[Index].MaterialSlotName.IsNone()) {
          Slots[Index].MaterialSlotName = Material->GetFName();
        }
        // Preserve imported slot names used by FBX reimport/section matching.
        if (Slots[Index].ImportedMaterialSlotName.IsNone()) {
          FName Candidate = Material->GetFName();
          int32 Suffix = 0;
          auto IsUsed = [&Slots, Index](FName Name) {
            for (int32 Other = 0; Other < Slots.Num(); ++Other) {
              if (Other != Index && Slots[Other].ImportedMaterialSlotName == Name) return true;
            }
            return false;
          };
          while (IsUsed(Candidate)) {
            Candidate = FName(*(Material->GetName() + TEXT("_") + FString::FromInt(++Suffix)));
          }
          Slots[Index].ImportedMaterialSlotName = Candidate;
        }
      }
      if (AssetType == TEXT("3dplant") && !bOpaqueMesh && !bSuppressBillboardExport) {
        TMap<int32, int32> BillboardGroupsByLod;
        if (const auto *Lods = PlantLodsByVariant.Find(MeshVariantKey)) {
          for (const auto &Lod : *Lods) if (Lod.bBillboard) BillboardGroupsByLod.Add(Lod.LodIndex, Lod.MaterialGroupId);
        }
        // 旧任务未在 modelLods 声明材质角色时，仍以已核验的层级清单识别 Billboard。
        for (int32 Lod : GetSharedOnlyPlantLods(GetZionWindObject(LayerSources, *MeshVariantKey))) {
          if (!BillboardGroupsByLod.Contains(Lod)) BillboardGroupsByLod.Add(Lod, INDEX_NONE);
        }
        const TArray<int32> BillboardGroups = ZionPlantMaterialGroups.FilterByPredicate(IsBillboardGroup);
        for (const auto &Lod : BillboardGroupsByLod) {
          int32 GroupId = Lod.Value;
          if (GroupId == INDEX_NONE && BillboardGroups.Num() == 1) GroupId = BillboardGroups[0];
          const FZionPlantMaterialInputs *Inputs = ZionPlantInputsByGroup.Find(GroupId);
          if (!Inputs || !IsBillboardGroup(GroupId)) {
            if (ReimportTarget) continue;
            GAssetHiveImportFailed = true;
            UE_LOG(LogTemp, Error, TEXT("AssetHive: %s LOD%d requires an unambiguous Billboard texture group"), *StaticMesh->GetName(), Lod.Key);
            continue;
          }
          const bool bStaticBillboard = bMicroPlant ||
              (!bHasZionNativeWind && PlantProfile.SyntheticWind == EPlantSyntheticWind::None);
          bool bRemapDeclared = false;
          const bool bRemappedUV3 = bHasZionNativeWind && ResolveZionNativeUV3(NativePlantWind, {}, true, bRemapDeclared);
          const FString Scope = bNamedZionPlant ? NamedMaterialCacheKeys.FindRef(GroupId) : FString::FromInt(GroupId);
          const FString WindCompatibility = bNamedZionPlant && bHasZionNativeWind ? FString()
              : FString::Printf(TEXT("%.17g|%.17g|%.17g|%.17g|%.17g|%.17g|%.17g|"), PlantHeightCm,
                  DecodeBounds.Min.X, DecodeBounds.Min.Y, DecodeBounds.Min.Z,
                  DecodeBounds.Max.X, DecodeBounds.Max.Y, DecodeBounds.Max.Z) +
              AssetHiveZionPlantReuse::WindKey(NativePlantWind, {}) + TEXT("|") + AssetHiveZionPlantReuse::ObjectKey(LayerSource);
          const FString Compatibility = TEXT("billboard|") + Scope + TEXT("|") + Inputs->ParentPath +
              FString::Printf(TEXT("|%d|%d|%d|"), bStaticBillboard, Inputs->bUseVT, static_cast<int32>(Inputs->WindStyle)) + WindCompatibility;
          const bool bUnprovenWind = !bNamedZionPlant && AssetHiveZionPlantReuse::WindKey(NativePlantWind, {}).IsEmpty();
          const FString BillboardProof = bUnprovenWind ? FString() : AssetHiveZionPlantReuse::RemapProof(NativePlantWind, {}, bNativeMeshHasUV3);
          const FString CacheKey = AssetHiveZionPlantReuse::InstanceKey(Compatibility,
              MeshIdentity + FString::FromInt(Lod.Key), bRemappedUV3 || bUnprovenWind,
              BillboardProof);
          UMaterialInstanceConstant *Material = bNamedZionPlant ? SharedZionPlantInstances.FindRef(CacheKey)
                                                              : ZionPlantSlotInstances.FindRef(CacheKey);
          if (!Material) {
            const FString BillboardStem = bRemappedUV3 && BillboardProof.IsEmpty()
                ? Inputs->MaterialStem + TEXT("_") + MakeSafeObjectName(MeshVariantKey)
                : Inputs->MaterialStem;
            const FString BillboardName = ReserveZionPlantMaterialName(BillboardStem, CacheKey, ZionPlantNamesByIdentity, ZionPlantUsedMaterialNames);
            Material = CreatePlantMaterialInstance(Inputs->InstanceFolder, BillboardName,
                Inputs->Diffuse, Inputs->Normal, Inputs->ORM, Inputs->Opacity, Inputs->Subsurface,
                TEXT("billboard"), Inputs->bUseVT, false, Inputs->WindStyle, Inputs->ParentPath,
                /*bAutoMasked=*/true, PlantHeightCm, LayerSource.Get(), DecodeBounds, false, bStaticBillboard,
                Inputs->bOpacityInDiffuseAlpha, &Dependencies);
            if (Material && bHasZionNativeWind && !Dependencies.Kept.Contains(Material)) {
              ApplyZionNativeWindParameters(Material, NativePlantWind, {}, false);
              ApplyPlantBillboardWindPolicy(Material, bStaticBillboard);
              UMaterialEditingLibrary::UpdateMaterialInstance(Material);
              Material->MarkPackageDirty();
              FinalizeImportedAsset(Material);
            }
            if (Material) {
              ZionPlantSlotInstances.Add(CacheKey, Material);
              if (bNamedZionPlant) SharedZionPlantInstances.Add(CacheKey, Material);
            }
          }
          if (!ReimportTarget && !AssignPlantBillboardLodMaterial(StaticMesh, Lod.Key, Material)) {
            GAssetHiveImportFailed = true;
            UE_LOG(LogTemp, Error, TEXT("AssetHive: failed to assign %s Billboard material to LOD%d"), *StaticMesh->GetName(), Lod.Key);
          }
        }
      }
      if (ReimportTarget) {
        if (bWriteMesh) StaticMesh->PostEditChange();
        continue;
      }
      if ((bOpaqueMesh || bSuppressBillboardExport) &&
          BillboardSlotIndexes.Num() > 0) {
        // 引用 billboard 槽位的 section 先回落到 Atlas 槽位，再交给引擎移除尾部
        // 未使用材质槽，保证 OPAQUE 网格材质列表里不再出现 billboard 槽位。
        const int32 BillboardRemapTarget =
            AtlasSlotIndex == INDEX_NONE ? 0 : AtlasSlotIndex;
        FMeshSectionInfoMap &SectionInfoMap = StaticMesh->GetSectionInfoMap();
        int32 RemappedSectionCount = 0;
        const int32 SourceModelCount = StaticMesh->GetNumSourceModels();
        for (int32 LodIndex = 0; LodIndex < SourceModelCount; ++LodIndex) {
          const int32 SectionCount = SectionInfoMap.GetSectionNumber(LodIndex);
          for (int32 SectionIndex = 0; SectionIndex < SectionCount;
               ++SectionIndex) {
            FMeshSectionInfo SectionInfo =
                SectionInfoMap.Get(LodIndex, SectionIndex);
            if (BillboardSlotIndexes.Contains(SectionInfo.MaterialIndex)) {
              SectionInfo.MaterialIndex = BillboardRemapTarget;
              SectionInfoMap.Set(LodIndex, SectionIndex, SectionInfo);
              RemappedSectionCount++;
            }
          }
        }
        UStaticMesh::RemoveUnusedMaterialSlots(StaticMesh);
        UE_LOG(LogTemp, Display,
               TEXT("AssetHive import: %s 移除 OPAQUE 变体的 billboard 材质槽 %d 个"
                    "（重映射 section %d 个）"),
               *StaticMesh->GetName(), BillboardSlotIndexes.Num(),
               RemappedSectionCount);
      }
      StaticMesh->PostEditChange();
      StaticMesh->MarkPackageDirty();
      FinalizeImportedAsset(StaticMesh);
      if (bIs3DAsset) {
        Configure3DAssetCollision(StaticMesh);
      } else if (AssetType == TEXT("3dplant")) {
        ConfigurePlantAssetCollision(StaticMesh, PlantProfile);
      }
    }

    if (bSkippedNewMeshes) {
      GAssetHiveImportFailed = true;
      FailureMessage = TEXT("新网格未导入：") + FirstImportError;
    }
    // The import target is authoritative here. AssetRegistry visibility can lag
    // behind synchronous imports until later in the frame, so gating this on
    // HasAssets may suppress the post-import Content Browser navigation.
    if (OutImportedFolders && !GAssetHiveImportFailed) {
      OutImportedFolders->AddUnique(AssetFolder);
    }
    SetStageProgress(static_cast<float>(AssetEndProgress),
                     FString::Printf(TEXT("资产完成: %s"), *AssetName), false);
  }
  SetStageProgress(100.0f, TEXT("导入完成"), false);
#if (ENGINE_MAJOR_VERSION >= 5 && ENGINE_MINOR_VERSION >= 4)
  if (bNeedRestoreInterchange) {
    if (IConsoleVariable *InterchangeEnable =
            IConsoleManager::Get().FindConsoleVariable(
                TEXT("Interchange.FeatureFlags.Import.Enable"))) {
      InterchangeEnable->Set(bInterchangeOriginalValue);
      UE_LOG(LogTemp, Display,
             TEXT("AssetHive import: restore Interchange flag = %s"),
             bInterchangeOriginalValue ? TEXT("true") : TEXT("false"));
    }
  }
#endif
  UE_LOG(LogTemp, Display, TEXT("AssetHive import completed: %s"),
         *DestinationPath);
  return bAnyAssetFailed || GAssetHiveImportFailed ? 1 : 0;
}


#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "PackageTools.h"
#include "MeshDescription.h"
#include "StaticMeshAttributes.h"
#include "UObject/GCObjectScopeGuard.h"
#include "UObject/SavePackage.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveOverwriteConfirmationTest, "AssetHive.Import.OverwriteConfirmation",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveOverwriteConfirmationTest::RunTest(const FString&) {
  FAssetHiveMeshStaging Fixture;
  Fixture.Folder = FString(UAssetHiveSettings::EnvironmentImportRootPath) / TEXT("HDRI") /
      (TEXT("AssetHiveOverwriteTest_") + FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT("_test"));
  const FString Source = FPaths::CreateTempFilename(*FPaths::ProjectSavedDir(), TEXT("AssetHiveOverwrite"), TEXT(".hdr"));
  ON_SCOPE_EXIT { IFileManager::Get().Delete(*Source); };
  const ANSICHAR Header[] = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 8 +X 16\n";
  const uint8 Pixel[] = {64, 96, 128, 128};
  TArray<uint8> Image;
  Image.Append(reinterpret_cast<const uint8*>(Header), UE_ARRAY_COUNT(Header) - 1);
  for (int32 Index = 0; Index < 8 * 16; ++Index) Image.Append(Pixel, UE_ARRAY_COUNT(Pixel));
  if (!TestTrue(TEXT("Write HDRI fixture"), FFileHelper::SaveArrayToFile(Image, *Source))) return false;

  auto Slot = MakeShared<FJsonObject>();
  Slot->SetStringField(TEXT("slot"), TEXT("hdr"));
  Slot->SetStringField(TEXT("file"), Source);
  auto Asset = MakeShared<FJsonObject>();
  Asset->SetStringField(TEXT("id"), TEXT("test"));
  Asset->SetStringField(TEXT("name"), TEXT("Sky"));
  Asset->SetStringField(TEXT("assetType"), TEXT("hdri"));
  Asset->SetStringField(TEXT("assetFolderName"), FPaths::GetCleanFilename(Fixture.Folder));
  Asset->SetStringField(TEXT("categoryFolder"), TEXT("LegacySkyCategory"));
  Asset->SetArrayField(TEXT("textureFiles"), {MakeShared<FJsonValueString>(Source)});
  Asset->SetArrayField(TEXT("textureSlots"), {MakeShared<FJsonValueObject>(Slot)});
  auto Job = MakeShared<FJsonObject>();
  Job->SetArrayField(TEXT("assets"), {MakeShared<FJsonValueObject>(Asset)});
  auto* Importer = NewObject<UAssetHiveImportCommandlet>();
  FGCObjectScopeGuard Guard(Importer);
  TArray<FString> Folders;
  TArray<TSharedPtr<FJsonValue>> Results;
  int32 Prompts = 0;
  bool bAllowOverwrite = false;
  const auto RunImport = [&] {
    return Importer->ImportJob(Job, TEXT("/Game/LegacyAssetHiveRoot"), {}, &Folders, &Results,
        [&](const FString& Name, const FString& Path) {
          ++Prompts;
          TestEqual(TEXT("Prompt names the asset"), Name, FString(TEXT("Sky")));
          TestEqual(TEXT("HDRI ignores the general root and legacy category"), Path, Fixture.Folder);
          return bAllowOverwrite;
        });
  };
  if (!TestEqual(TEXT("Import fresh asset"), RunImport(), 0) ||
      !TestEqual(TEXT("New asset produces no prompt"), Prompts, 0) ||
      !TestEqual(TEXT("New asset produces one folder"), Folders.Num(), 1)) return false;
  TestEqual(TEXT("HDRI imports under the fixed environment directory"), Folders[0], Fixture.Folder);
  TArray<FAssetData> Assets;
  FAssetRegistryModule::GetRegistry().GetAssetsByPath(FName(*Folders[0]), Assets);
  if (!TestEqual(TEXT("Imported HDRI is registered"), Assets.Num(), 1)) return false;
  UObject* ImportedAsset = Assets[0].GetAsset();
  if (!TestNotNull(TEXT("Imported HDRI is in memory"), ImportedAsset)) return false;
  UPackage* Package = ImportedAsset->GetPackage();
  Package->SetDirtyFlag(false);

  TestEqual(TEXT("Declining overwrite is a completed request"), RunImport(), 0);
  TestEqual(TEXT("Existing unsaved asset prompts once"), Prompts, 1);
  TestTrue(TEXT("Declining overwrite reports a skipped asset"), Results.Num() == 1 &&
      Results[0]->AsObject()->GetStringField(TEXT("status")) == TEXT("skipped"));
  TestTrue(TEXT("Declining leaves the existing package untouched"), Folders.IsEmpty() && !Package->IsDirty());

  bAllowOverwrite = true;
  TestEqual(TEXT("Confirming overwrite imports the asset"), RunImport(), 0);
  TestEqual(TEXT("A new request asks again"), Prompts, 2);
  TestTrue(TEXT("Confirming reports success"), Results.Num() == 1 &&
      Results[0]->AsObject()->GetStringField(TEXT("status")) == TEXT("success"));
  TestTrue(TEXT("Confirmed overwrite dirties the imported package"), Package->IsDirty());
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveMeshOverwritePolicyTest, "AssetHive.Import.MeshOverwritePolicy",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveMeshOverwritePolicyTest::RunTest(const FString&) {
  FAssetHiveMeshStaging Fixture;
  const FString Folder = Fixture.GetFolder();
  auto* Material = NewObject<UMaterialInstanceConstant>(CreatePackage(*(Folder / TEXT("MI_Artist"))),
      TEXT("MI_Artist"), RF_Public | RF_Standalone);
  Material->SetParentEditorOnly(UMaterial::GetDefaultMaterial(MD_Surface));
  auto* Texture = NewObject<UTexture2D>(CreatePackage(*(Folder / TEXT("T_Artist"))), TEXT("T_Artist"), RF_Public | RF_Standalone);
  auto* Foliage = NewObject<UFoliageType_InstancedStaticMesh>(CreatePackage(*(Folder / TEXT("FT_Artist"))),
      TEXT("FT_Artist"), RF_Public | RF_Standalone);
  for (UObject* Object : TArray<UObject*>{Material, Texture, Foliage}) Object->GetPackage()->SetDirtyFlag(false);
  FAssetHiveDependencyPolicy Policy;
  Policy.bSelective = true;
  Policy.bCreateMissing = false;
  UTexture2D* ResolvedTexture = nullptr;
  TestTrue(TEXT("A deleted dependency stays deleted"), Policy.Reuse(Folder, TEXT("T_Missing"), ResolvedTexture) && !ResolvedTexture);
  Policy.bCreateMissing = true;
  TestFalse(TEXT("A new mesh may create a missing dependency"), Policy.Reuse(Folder, TEXT("T_Missing"), ResolvedTexture));
  TestTrue(TEXT("A new mesh reuses an existing shared texture"),
           Policy.Reuse(Folder, TEXT("T_Artist"), ResolvedTexture) && ResolvedTexture == Texture);
  UMaterialInstanceConstant* ResolvedMaterial = nullptr;
  TestTrue(TEXT("Existing MI reused"), Policy.Reuse(Folder, TEXT("MI_Artist"), ResolvedMaterial) && ResolvedMaterial == Material);

  for (int32 Mask = 0; Mask < 8; ++Mask) {
    FAssetHiveDependencyPolicy Selection;
    Selection.bSelective = Mask != 7;
    Selection.bOverwriteMaterials = (Mask & 1) != 0;
    Selection.bOverwriteTextures = (Mask & 2) != 0;
    Selection.bOverwriteMeshes = (Mask & 4) != 0;
    Selection.bCreateMissing = false;
    TestEqual(TEXT("Only selected textures are overwritten"),
        Selection.Reuse(Folder, TEXT("T_Artist"), ResolvedTexture), !Selection.bOverwriteTextures);
    TestEqual(TEXT("Only selected material instances are overwritten"),
        Selection.Reuse(Folder, TEXT("MI_Artist"), ResolvedMaterial), !Selection.bOverwriteMaterials);
    Selection.bCreateMissing = true;
    TestFalse(TEXT("First imports can create a missing texture for every selection"),
        Selection.Reuse(Folder, TEXT("T_Missing"), ResolvedTexture));
  }

  auto MakeMesh = [&](const TCHAR* Name, TArray<FName> Groups, float Size) {
    auto* Mesh = NewObject<UStaticMesh>(CreatePackage(*(Folder / Name)), Name, RF_Public | RF_Standalone);
    FMeshDescription Description;
    FStaticMeshAttributes Attributes(Description);
    Attributes.Register();
    for (FName GroupName : Groups) {
      Mesh->GetStaticMaterials().Add(FStaticMaterial(nullptr, GroupName, GroupName));
      const auto Group = Description.CreatePolygonGroup();
      Attributes.GetPolygonGroupMaterialSlotNames()[Group] = GroupName;
      TArray<FVertexInstanceID> Corners;
      for (int32 K = 0; K < 3; ++K) {
        const auto Vertex = Description.CreateVertex();
        Attributes.GetVertexPositions()[Vertex] = FVector3f(K == 1 ? Size : 0, K == 2 ? Size : 0, Group.GetValue());
        Corners.Add(Description.CreateVertexInstance(Vertex));
      }
      Description.CreateTriangle(Group, Corners);
    }
    Mesh->AddSourceModel();
    Mesh->CreateMeshDescription(0, MoveTemp(Description));
    Mesh->CommitMeshDescription(0);
    return Mesh;
  };
  UStaticMesh* Target = MakeMesh(TEXT("SM_Artist"), {TEXT("Wood"), TEXT("Rope")}, 1);
  UStaticMesh* Source = MakeMesh(TEXT("SM_Incoming"), {TEXT("Rope"), TEXT("Stone"), TEXT("Wood")}, 4);
  Target->GetStaticMaterials()[0] = FStaticMaterial(Material, TEXT("ArtistLabel"), TEXT("Wood"));
  Target->GetStaticMaterials().Add(FStaticMaterial(Material, TEXT("Extra"), TEXT("Extra")));
  FMeshSectionInfo Override;
  Override.MaterialIndex = 2;
  Target->GetSectionInfoMap().Set(0, 0, Override);
  Policy.bCreateMissing = false;
  TestTrue(TEXT("Existing FoliageType is untouched"), CreateFoliageTypeAsset(Folder, TEXT("Artist"), Target, &Policy) == Foliage);
  TestNull(TEXT("Geometry-only does not assign the foliage mesh"), Foliage->GetStaticMesh());
  if (!TestTrue(TEXT("Replaced geometry"), ReplaceAssetHiveMeshGeometry(Target, Source, FString(), {}))) return false;
  FStaticMeshCompilingManager::Get().FinishCompilation({Target});
  TestEqual(TEXT("Three incoming triangles"), Target->GetMeshDescription(0)->Triangles().Num(), 3);
  TestTrue(TEXT("Artist slot name and MI survive"), Target->GetStaticMaterials()[0].MaterialSlotName == TEXT("ArtistLabel") &&
      Target->GetStaticMaterials()[0].MaterialInterface == Material);
  TestNull(TEXT("An intentionally empty binding stays empty"), Target->GetStaticMaterials()[1].MaterialInterface.Get());
  TestEqual(TEXT("Rope moved to the first section"), Target->GetSectionInfoMap().Get(0, 0).MaterialIndex, 1);
  TestEqual(TEXT("Wood keeps its artist section override"), Target->GetSectionInfoMap().Get(0, 2).MaterialIndex, 2);
  TestEqual(TEXT("New slot appended after existing indices"), Target->GetMaterialIndexFromImportedMaterialSlotName(TEXT("Stone")), 3);
  // Two meshes from one file can have different destination states. Publish the new
  // mesh with its references remapped to the existing shared material.
  Source->GetStaticMaterials()[0].MaterialInterface = Material;
  const FString NewFolder = Folder / TEXT("New");
  auto* Shared = NewObject<UMaterialInstanceConstant>(CreatePackage(*(NewFolder / TEXT("MI_Artist"))),
      TEXT("MI_Artist"), RF_Public | RF_Standalone);
  Shared->GetPackage()->SetDirtyFlag(false);
  auto* NewMesh = Cast<UStaticMesh>(Fixture.PublishNewAsset(Source, Folder, NewFolder));
  if (!TestNotNull(TEXT("Missing mesh created"), NewMesh)) return false;
  TestTrue(TEXT("New mesh uses the project material"), NewMesh->GetStaticMaterials()[0].MaterialInterface == Shared);
  TestFalse(TEXT("Publishing a new mesh preserves its shared MI"), Shared->GetPackage()->IsDirty());
  for (UObject* Object : TArray<UObject*>{Material, Texture, Foliage})
    TestFalse(Object->GetName() + TEXT(" package stays clean"), Object->GetPackage()->IsDirty());
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHive3DTextureVTPresetTest,
    "AssetHive.Import.ThreeDTextureVTPreset",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHive3DTextureVTPresetTest::RunTest(const FString &Parameters) {
  const FString Folder = TEXT("/Game/__AssetHiveTesting/Tex");
  TestEqual(TEXT("New prop albedo follows the capped size and type"),
            ZionTextureName(Folder, TEXT("T_Env_Props_Box_01_AL"), TEXT("albedo"),
                            ResolveEnvironmentAssetProfile({TEXT("Props")}), TEXT("4K")),
            FString(TEXT("T_Env_Props_Box_01_2K_D")));
  const auto LargeKit = ResolveEnvironmentAssetProfile({TEXT("Kit"), TEXT("MEGA")});
  TestEqual(TEXT("Large kit normal max"), EnvironmentTextureLimit(LargeKit, TEXT("normal")), 4096);
  TestEqual(TEXT("Large kit mask max"), EnvironmentTextureLimit(LargeKit, TEXT("mask")), 2048);
  TestEqual(TEXT("Temp max"), EnvironmentTextureLimit(
      ResolveEnvironmentAssetProfile({TEXT("Dressing"), TEXT("Temp")}), TEXT("albedo")), 2048);
  const TArray<TPair<int32, bool>> Cases = {{512, false}, {1024, true}, {2048, true}};
  for (const auto &Case : Cases) {
    UTexture2D *Texture = UTexture2D::CreateTransient(Case.Key, Case.Key, PF_B8G8R8A8);
    if (!TestNotNull(TEXT("创建 VT 预设测试纹理"), Texture)) return false;
    FGCObjectScopeGuard TextureGuard(Texture);
    for (const TCHAR *Tag : {TEXT("Props"), TEXT("Kit"), TEXT("Kits"),
                             TEXT("Destructible"), TEXT("Dressing"), TEXT("MEGA")}) {
      const FEnvironmentAssetProfile Profile = ResolveEnvironmentAssetProfile({FString(Tag)});
      for (const TCHAR *Slot : {TEXT("albedo"), TEXT("normal"), TEXT("orm"), TEXT("mask")}) {
        const FString Label = FString::Printf(TEXT("%s/%s/%d"), Tag, Slot, Case.Key);
        Apply3DAssetTexturePreset(Texture, Slot, Profile, true);
        TestEqual(Label + TEXT(" 的 VT 预设"), static_cast<bool>(Texture->VirtualTextureStreaming), Case.Value);
        const int32 ExpectedMax = Case.Key == 2048 && !Profile.bHighResPreset &&
                                     FString(Slot) != TEXT("albedo") && FString(Slot) != TEXT("normal")
                                     ? 1024 : Case.Key;
        TestEqual(Label + TEXT(" 保持原有尺寸预设"), Texture->MaxTextureSize, ExpectedMax);
        Apply3DAssetTexturePreset(Texture, Slot, Profile, false);
        TestFalse(Label + TEXT(" 遵守工程 VT 导入开关"), Texture->VirtualTextureStreaming);
      }
    }
  }
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveMeshImportPerfTest,
    "AssetHive.Import.HighPolyTiming",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveMeshImportPerfTest::RunTest(const FString &Parameters) {
  FString Source;
  if (!FParse::Value(FCommandLine::Get(), TEXT("AssetHivePerfSource="), Source)) {
    AddInfo(TEXT("Skipped: supply -AssetHivePerfSource=<fbx> for an isolated high-poly measurement."));
    return true;
  }
  if (!TestTrue(TEXT("Source exists"), FPaths::FileExists(Source))) return false;
  const bool bBaseline = FParse::Param(FCommandLine::Get(), TEXT("AssetHivePerfBaseline"));
  UAssetImportTask *Task = NewObject<UAssetImportTask>();
  FGCObjectScopeGuard TaskGuard(Task);
  Task->Filename = Source;
  Task->DestinationPath = TEXT("/Game/__AssetHivePerf_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
  Task->DestinationName = TEXT("HighPolyProbe");
  Task->bAutomated = true;
  Task->bAsync = false;
  Task->bSave = false;
  UFbxImportUI *Options = MakeStaticMeshImportOptions();
  if (bBaseline) {
    Options->StaticMeshImportData->bBuildNanite = false;
    Options->StaticMeshImportData->NormalImportMethod = FBXNIM_ComputeNormals;
  }
  Task->Options = Options;
  // Use the same legacy FBX path as ImportJob without changing a project setting.
  IConsoleVariable *Interchange = IConsoleManager::Get().FindConsoleVariable(TEXT("Interchange.FeatureFlags.Import.Enable"));
  const bool bInterchange = Interchange && Interchange->GetBool();
  if (Interchange) Interchange->Set(false);
  const double Start = FPlatformTime::Seconds();
  FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get().ImportAssetTasks({Task});
  if (Interchange) Interchange->Set(bInterchange);
  UStaticMesh *Mesh = nullptr;
  for (UObject *Object : Task->GetObjects()) {
    if (UStaticMesh *Imported = Cast<UStaticMesh>(Object)) { Mesh = Imported; break; }
  }
  if (!TestNotNull(TEXT("Mesh imported"), Mesh)) return false;
  const double ImportedAt = FPlatformTime::Seconds();
  FStaticMeshCompilingManager::Get().FinishCompilation({Mesh});
  if (!GetMutableNaniteSettings(Mesh)->bEnabled) {
    Mesh->PreEditChange(nullptr);
    GetMutableNaniteSettings(Mesh)->bEnabled = true;
    Mesh->PostEditChange();
    FStaticMeshCompilingManager::Get().FinishCompilation({Mesh});
  }
  FinalizeImportedAsset(Mesh);
  TestTrue(TEXT("Nanite retained"), GetMutableNaniteSettings(Mesh)->bEnabled);
  TestTrue(TEXT("Mesh stays dirty"), Mesh->GetOutermost()->IsDirty());
  TestNotNull(TEXT("Source geometry retained"), Mesh->GetMeshDescription(0));
  if (!bBaseline) TestFalse(TEXT("Authored normals retained"), Mesh->GetSourceModel(0).BuildSettings.bRecomputeNormals);
  UE_LOG(LogTemp, Display, TEXT("AssetHivePerf: baseline=%d import=%.3fs ready=%.3fs"),
      bBaseline, ImportedAt - Start, FPlatformTime::Seconds() - Start);
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveDirtyImportTest,
    "AssetHive.Import.UnsavedPackages",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveDirtyImportTest::RunTest(const FString &Parameters) {
  const FString Root = TEXT("/Game/__AssetHiveDirty_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
  // All asset kinds share the explicit dirty finalization contract, including
  // packages that started clean (the reimport case).
  UClass *Classes[] = {UStaticMesh::StaticClass(), UTexture2D::StaticClass(),
      UMaterialInstanceConstant::StaticClass(), UFoliageType_InstancedStaticMesh::StaticClass()};
  for (UClass *Class : Classes) {
    UPackage *Package = CreatePackage(*(Root / Class->GetName()));
    UObject *Object = NewObject<UObject>(Package, Class, FName(TEXT("Probe")), RF_Public | RF_Standalone);
    Package->SetDirtyFlag(false);
    FinalizeImportedAsset(Object);
    TestTrue(TEXT("Imported package is dirty"), Package->IsDirty());
    TestFalse(TEXT("Finalization does not write uasset"), FPaths::FileExists(
        FPackageName::LongPackageNameToFilename(Package->GetName(), FPackageName::GetAssetPackageExtension())));
  }
  const FString Source = FPaths::ProjectSavedDir() / TEXT("AssetHiveDirtyProbe.png");
  TArray<FColor> Pixels;
  Pixels.Init(FColor(128, 64, 255, 255), 16);
  TArray64<uint8> Png;
  FImageUtils::PNGCompressImageArray(4, 4, Pixels, Png);
  if (!TestTrue(TEXT("Write source fixture"), FFileHelper::SaveArrayToFile(Png, *Source))) return false;
  auto Asset = MakeShared<FJsonObject>();
  Asset->SetStringField(TEXT("name"), TEXT("DirtyProbe"));
  Asset->SetStringField(TEXT("id"), TEXT("test"));
  Asset->SetStringField(TEXT("assetType"), TEXT("hdri"));
  Asset->SetStringField(TEXT("assetFolderName"), FPaths::GetCleanFilename(Root) + TEXT("_test"));
  Asset->SetArrayField(TEXT("textureFiles"), {MakeShared<FJsonValueString>(Source)});
  auto Slot = MakeShared<FJsonObject>();
  Slot->SetStringField(TEXT("file"), Source);
  Slot->SetStringField(TEXT("slot"), TEXT("HDR"));
  Asset->SetArrayField(TEXT("textureSlots"), {MakeShared<FJsonValueObject>(Slot)});
  auto Job = MakeShared<FJsonObject>();
  Job->SetArrayField(TEXT("assets"), {MakeShared<FJsonValueObject>(Asset)});
  UAssetHiveImportCommandlet *Importer = NewObject<UAssetHiveImportCommandlet>();
  FGCObjectScopeGuard ImporterGuard(Importer);
  for (int32 Pass = 0; Pass < 2; ++Pass) {
    TArray<FString> Folders;
    TestEqual(TEXT("Import job completes"), Importer->ImportJob(Job, Root, {}, &Folders), 0);
    if (!TestEqual(TEXT("Imported folder returned"), Folders.Num(), 1)) break;
    TestTrue(TEXT("Imported folder carries asset ID"),
             Folders[0].EndsWith(TEXT("_test"), ESearchCase::IgnoreCase));
    const FString PackageName = Folders[0] / TEXT("T_DirtyProbe_test_HDR");
    UTexture2D *Texture = FindObject<UTexture2D>(nullptr, *(PackageName + TEXT(".T_DirtyProbe_test_HDR")));
    if (!TestNotNull(TEXT("Texture available before saving"), Texture)) break;
    TestTrue(TEXT("Imported texture source ready"), Texture->Source.IsValid());
    TestTrue(TEXT("Imported texture stays dirty"), Texture->GetOutermost()->IsDirty());
    TestFalse(TEXT("Import job never writes uasset"), FPaths::FileExists(
        FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension())));
    Texture->GetOutermost()->SetDirtyFlag(false);
  }
  IFileManager::Get().Delete(*Source);
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FZionAssetHiveGeneratedTextureSaveTest,
    "AssetHive.Import.GeneratedTextureSave",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FZionAssetHiveGeneratedTextureSaveTest::RunTest(const FString &Parameters) {
  const FString Token = FGuid::NewGuid().ToString(EGuidFormats::Digits);
  const FString MountRoot = TEXT("/AssetHiveTextureProbe_") + Token + TEXT("/");
  const FString DiskRoot = FPaths::ConvertRelativePathToFull(
      FPaths::ProjectSavedDir() / TEXT("Automation/AssetHive") / Token) + TEXT("/");
  IFileManager::Get().MakeDirectory(*DiskRoot, true);
  FPackageName::RegisterMountPoint(MountRoot, DiskRoot);
  TArray<FString> PackageNames;
  ON_SCOPE_EXIT {
    TArray<UPackage *> Packages;
    for (const FString &Name : PackageNames) {
      if (UPackage *Package = FindPackage(nullptr, *Name)) {
        Package->SetDirtyFlag(false);
        Packages.Add(Package);
      }
    }
    FText Error;
    UPackageTools::UnloadPackages(Packages, Error);
    FPackageName::UnRegisterMountPoint(MountRoot, DiskRoot);
    IFileManager::Get().DeleteDirectory(*DiskRoot, false, true);
  };
  UTexture2D *Source = NewObject<UTexture2D>(GetTransientPackage());
  FGCObjectScopeGuard SourceGuard(Source);
  TArray<FColor> Pixels;
  FPlantAssetProfile Profile;
  FSavePackageArgs SaveArgs;
  SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
  SaveArgs.bSlowTask = false;
  auto CheckPixels = [this](UTexture2D *Texture, FColor Expected, int32 PixelCount) {
    FTexturePixels Actual;
    if (!TestTrue(TEXT("源像素可读取"), ReadTexturePixels(Texture, Actual))) return;
    TestEqual(TEXT("像素数量保持完整"), Actual.Pixels.Num(), PixelCount);
    bool bPixelsMatch = true;
    for (const FColor &Pixel : Actual.Pixels) {
      if (Pixel != Expected) { bPixelsMatch = false; break; }
    }
    TestTrue(TEXT("源 RGBA 保持一致"), bPixelsMatch);
  };
  for (int32 Kind = 0; Kind < 3; ++Kind) {
    const FString Name = FString::Printf(TEXT("T_Probe_%d"), Kind);
    const FString PackageName = MountRoot + Name;
    PackageNames.Add(PackageName);
    const FString Filename = DiskRoot + Name + FPackageName::GetAssetPackageExtension();
    UTexture2D *Previous = nullptr;
    FColor Expected;
    for (int32 Pass = 0; Pass < 3; ++Pass) {
      const int32 Size = Kind == 0 && Pass == 1 ? 512 : 4;
      Expected = FColor(37 + Pass, 128 + Pass, 203 - Pass, 64 + Pass);
      Pixels.Init(Expected, Size * Size);
      Source->PreEditChange(nullptr);
      Source->Source.Init(Size, Size, 1, 1, TSF_BGRA8,
                           reinterpret_cast<const uint8 *>(Pixels.GetData()));
      Source->PostEditChange();
      UTexture2D *Texture = Kind == 0
          ? CreatePlantTextureAsset(MountRoot, Name, Source,
                                    EPlantTextureKind::Diffuse, Profile, false)
          : Kind == 1
          ? CreatePackedMaskTexture(MountRoot, Name, Source, 0, Source, 1,
                                    Source, 2, Source, 3, nullptr, nullptr)
          : CreatePackedORMTexture(MountRoot, Name, Source, Source, Source,
                                   nullptr, nullptr);
      if (!TestNotNull(TEXT("生成纹理成功"), Texture)) return false;
      if (Previous) TestTrue(TEXT("重导入复用同一对象"), Texture == Previous);
      Previous = Texture;
      const FColor Output = Kind == 2
          ? FColor(Expected.R, Expected.R, Expected.R, 255) : Expected;
      CheckPixels(Texture, Output, Size * Size);
      if (Kind == 0) {
        TestEqual(TEXT("新建和改尺寸重导入均按源尺寸设置预设"),
                  Texture->MaxTextureSize, FMath::Max(256, Size));
      }
      TestTrue(TEXT("导入保持未保存状态"), Texture->GetOutermost()->IsDirty());
      if (Pass == 0) TestFalse(TEXT("首次导入不自动落盘"), FPaths::FileExists(Filename));
      if (!TestTrue(TEXT("手动保存通过 BulkData 负载校验"),
                    UPackage::SavePackage(Texture->GetOutermost(), Texture,
                                          *Filename, SaveArgs))) return false;
    }
    UPackage *Package = Previous->GetOutermost();
    Previous = nullptr;
    FText Error;
    if (!TestTrue(TEXT("卸载已保存的测试包"), UPackageTools::UnloadPackages({Package}, Error))) {
      AddError(Error.ToString());
      return false;
    }
    UTexture2D *Reloaded = LoadObject<UTexture2D>(
        nullptr, *(PackageName + TEXT(".") + Name));
    if (!TestNotNull(TEXT("从磁盘重新载入纹理"), Reloaded)) return false;
    CheckPixels(Reloaded, Kind == 2
        ? FColor(Expected.R, Expected.R, Expected.R, 255) : Expected, 16);
  }
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveSurfaceResolutionTest,
	"AssetHive.Import.SurfaceResolutionBranches",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveSurfaceResolutionTest::RunTest(const FString&) {
	FAssetHiveMeshStaging Fixture;
	Fixture.Folder = TEXT("/Game/__AssetHiveSurface_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FString Source = FPaths::CreateTempFilename(*FPaths::ProjectSavedDir(), TEXT("Surface"), TEXT(".png"));
	ON_SCOPE_EXIT { IFileManager::Get().Delete(*Source); };
	TArray<FColor> Pixels;
	Pixels.Init(FColor(128, 128, 255, 128), 64);
	TArray64<uint8> Png;
	FImageUtils::PNGCompressImageArray(8, 8, Pixels, Png);
	if (!TestTrue(TEXT("写入测试纹理"), FFileHelper::SaveArrayToFile(Png, *Source))) return false;

	auto Asset = MakeShared<FJsonObject>();
	Asset->SetStringField(TEXT("name"), TEXT("Stone"));
	Asset->SetStringField(TEXT("id"), TEXT("test"));
	Asset->SetStringField(TEXT("assetType"), TEXT("surface"));
	Asset->SetStringField(TEXT("categoryFolder"), TEXT(""));
	Asset->SetStringField(TEXT("assetFolderName"), TEXT("Stone"));
	Asset->SetBoolField(TEXT("materialFolders"), true);
	auto Params = MakeShared<FJsonObject>();
	Params->SetNumberField(TEXT("baseTiling"), 2.5);
	Asset->SetObjectField(TEXT("materialParams"), Params);
	auto Slot = MakeShared<FJsonObject>();
	Slot->SetStringField(TEXT("file"), Source);
	Slot->SetStringField(TEXT("slot"), TEXT("BCR"));
	Asset->SetArrayField(TEXT("textureFiles"), {MakeShared<FJsonValueString>(Source)});
	Asset->SetArrayField(TEXT("textureSlots"), {MakeShared<FJsonValueObject>(Slot)});
	auto Job = MakeShared<FJsonObject>();
	Job->SetStringField(TEXT("resolution"), TEXT("4k"));
	Job->SetArrayField(TEXT("assets"), {MakeShared<FJsonValueObject>(Asset)});
	TestEqual(TEXT("兼容旧 job 的 4K 档位"), ResolveSurfaceResolution(Asset, Job), FString(TEXT("4K")));
	Job->SetStringField(TEXT("resolution"), TEXT("8k"));
    TestEqual(TEXT("未支持档位回退为 1K"), ResolveSurfaceResolution(Asset, Job), FString(TEXT("1K")));
    TestEqual(TEXT("无档位时默认 1K"), ResolveSurfaceResolution(Asset, MakeShared<FJsonObject>()), FString(TEXT("1K")));
	TestEqual(TEXT("2K/4K 共用 VT 父材质"), GetSurfaceParentPath(TEXT("4K")), GetSurfaceParentPath(TEXT("2K")));
	TestEqual(TEXT("VT 默认父材质"), UAssetHiveSettings::GetDefaultSurfaceParentMaterialPath(),
		FString(TEXT("/Game/MaterialLibrary/Environment/MI_Tiling/MI_Env_Tiling_VT_Simple.MI_Env_Tiling_VT_Simple")));
	auto* Importer = NewObject<UAssetHiveImportCommandlet>();
	FGCObjectScopeGuard Guard(Importer);
	UMaterialInstanceConstant* PreviousMI = nullptr;
	UTexture* PreviousTexture = nullptr;
	bool bPreviousVT = false;
	for (const FString Resolution : {FString(TEXT("4K")), FString(TEXT("1K")), FString(TEXT("2K")), FString(TEXT("4K"))}) {
		Asset->SetStringField(TEXT("surfaceResolution"), Resolution);
		const FString TextureName = TEXT("T_Env_Tile_Stone_test_BCR_") + Resolution;
		Slot->SetStringField(TEXT("objectName"), TextureName);
		Slot->SetStringField(TEXT("resolution"), Resolution);
		TArray<FString> Folders;
		if (!TestEqual(TEXT("导入分辨率分支"), Importer->ImportJob(Job, Fixture.Folder, {}, &Folders), 0)
			|| !TestEqual(TEXT("单个输出分支"), Folders.Num(), 1)) return false;
		TestTrue(TEXT("分辨率位于资产文件夹下"), Folders[0].EndsWith(TEXT("/") + Resolution));
		const FString MIName = TEXT("MI_Env_Tile_Stone_test_") + Resolution;
		auto* MI = LoadObject<UMaterialInstanceConstant>(nullptr, *(Folders[0] / TEXT("MI") / MIName + TEXT(".") + MIName));
		auto* Texture = LoadObject<UTexture2D>(nullptr, *(Folders[0] / TEXT("Tex") / TextureName + TEXT(".") + TextureName));
		if (!TestNotNull(TEXT("分支材质存在"), MI) || !TestNotNull(TEXT("分支纹理存在"), Texture)) return false;
		TestEqual(TEXT("父材质按分辨率选择"), MI->Parent->GetPathName(), GetSurfaceParentPath(Resolution));
		TestEqual(TEXT("1K 非 VT，2K/4K 开启 VT"), bool(Texture->VirtualTextureStreaming), Resolution != TEXT("1K"));
		TestEqual(TEXT("纹理最大尺寸按分支设置"), Texture->MaxTextureSize, Resolution == TEXT("1K") ? 1024 : Resolution == TEXT("4K") ? 4096 : 2048);
		UTexture* Bound = nullptr;
		MI->GetTextureParameterValue(FMaterialParameterInfo(Resolution == TEXT("1K") ? TEXT("BCR") : TEXT("BCR_VT")), Bound);
		TestEqual(TEXT("纹理绑定到实际父材质参数"), Bound, static_cast<UTexture*>(Texture));
		FLinearColor Tiling;
		MI->GetVectorParameterValue(FMaterialParameterInfo(TEXT("Tiling_Offset")), Tiling);
		TestEqual(TEXT("Base Tiling 保留"), Tiling, FLinearColor(2.5f, 2.5f, 0.f, 0.f));
		if (PreviousMI) {
			TestTrue(TEXT("相邻分支实例独立"), MI != PreviousMI);
			TestTrue(TEXT("相邻分支纹理独立"), Texture != PreviousTexture);
			TestEqual(TEXT("重导不改变另一分支 VT"), bool(PreviousTexture->VirtualTextureStreaming), bPreviousVT);
		}
		PreviousMI = MI;
		PreviousTexture = Texture;
		bPreviousVT = Resolution != TEXT("1K");
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveSurface3DMaterialTest,
		"AssetHive.Import.Surface3DMaterialBranch",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveSurface3DMaterialTest::RunTest(const FString&) {
	FAssetHiveMeshStaging Fixture;
	Fixture.Folder = TEXT("/Game/__AssetHiveSurface3D_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	TArray<FString> Sources;
	ON_SCOPE_EXIT { for (const FString& Source : Sources) IFileManager::Get().Delete(*Source); };
	TArray<FColor> Pixels;
	Pixels.Init(FColor(64, 128, 192, 255), 64);
	TArray64<uint8> Png;
	FImageUtils::PNGCompressImageArray(8, 8, Pixels, Png);
	auto Asset = MakeShared<FJsonObject>();
	Asset->SetStringField(TEXT("name"), TEXT("Stone"));
	Asset->SetStringField(TEXT("id"), TEXT("test"));
	Asset->SetStringField(TEXT("assetType"), TEXT("surface"));
	Asset->SetStringField(TEXT("surfaceExportMode"), TEXT("3d"));
	Asset->SetStringField(TEXT("categoryFolder"), TEXT(""));
	Asset->SetStringField(TEXT("assetFolderName"), TEXT("Stone"));
	TArray<TSharedPtr<FJsonValue>> Files, Slots;
	for (const FString SlotName : {FString(TEXT("Albedo")), FString(TEXT("Normal")), FString(TEXT("ORM"))}) {
		const FString Source = FPaths::CreateTempFilename(*FPaths::ProjectSavedDir(), TEXT("Surface3D"), TEXT(".png"));
		Sources.Add(Source);
		if (!TestTrue(TEXT("Write source"), FFileHelper::SaveArrayToFile(Png, *Source))) return false;
		auto Slot = MakeShared<FJsonObject>();
		Slot->SetStringField(TEXT("file"), Source);
		Slot->SetStringField(TEXT("slot"), SlotName);
		Slot->SetStringField(TEXT("objectName"), TEXT("T_Test_") + SlotName);
		Files.Add(MakeShared<FJsonValueString>(Source));
		Slots.Add(MakeShared<FJsonValueObject>(Slot));
	}
	Asset->SetArrayField(TEXT("textureFiles"), Files);
	Asset->SetArrayField(TEXT("textureSlots"), Slots);
	auto Job = MakeShared<FJsonObject>();
	Job->SetArrayField(TEXT("assets"), {MakeShared<FJsonValueObject>(Asset)});
	auto* Importer = NewObject<UAssetHiveImportCommandlet>();
	FGCObjectScopeGuard Guard(Importer);
	UMaterialInstanceConstant* Previous = nullptr;
	for (const FString Resolution : {FString(TEXT("1K")), FString(TEXT("2K")), FString(TEXT("4K"))}) {
		Asset->SetStringField(TEXT("surfaceResolution"), Resolution);
		TArray<FString> Folders;
		if (!TestEqual(TEXT("Import texture-only 3D branch"), Importer->ImportJob(Job, Fixture.Folder, {}, &Folders), 0)
				|| !TestEqual(TEXT("One branch"), Folders.Num(), 1)) return false;
		TestTrue(TEXT("Separate representation folder"), Folders[0].EndsWith(TEXT("/3DAssets/") + Resolution));
		const FString MIName = TEXT("MI_Env_Tile_Stone_test_") + Resolution;
		auto* MI = LoadObject<UMaterialInstanceConstant>(nullptr, *(Folders[0] / MIName + TEXT(".") + MIName));
		if (!TestNotNull(TEXT("3D instance"), MI)) return false;
		TestEqual(TEXT("3D Assets parent"), MI->Parent.Get(), UAssetHiveSettings::GetAssetParentMaterial(TEXT("Dressing"), false));
		const TArray<FString> Parameters = {UAssetHiveSettings::GetAssetAlbedoParameter(), UAssetHiveSettings::GetAssetNormalParameter(), UAssetHiveSettings::GetAssetORMTextureParameter()};
		for (int32 Index = 0; Index < Slots.Num(); ++Index) {
			UTexture* Bound = nullptr;
			MI->GetTextureParameterValue(FMaterialParameterInfo(*Parameters[Index]), Bound);
			if (!TestNotNull(TEXT("Texture actually bound"), Bound)) return false;
			TestTrue(TEXT("VT matches parent even for small maps"), bool(Bound->VirtualTextureStreaming));
			TestTrue(TEXT("Branch texture isolated"), Bound->GetPathName().StartsWith(Folders[0] + TEXT("/")));
			TestEqual(TEXT("Data maps linear, diffuse sRGB"), bool(Bound->SRGB), Index == 0);
			if (Index == 2) TestEqual(TEXT("ORM masks compression"), Bound->CompressionSettings.GetValue(), TC_Masks);
		}
		if (Previous) TestTrue(TEXT("Resolution instances independent"), Previous != MI);
		Previous = MI;
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveMaskMip0DensityTest,
    "AssetHive.Import.MaskMip0Density",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveMaskMip0DensityTest::RunTest(const FString& Parameters) {
  auto* Texture = NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient);
  Texture->Source.Init(2048, 1024, 1, 1, TSF_BGRA8);
  Texture->MaxTextureSize = 1024;
  Texture->VirtualTextureStreaming = false;
  Texture->PostEditChange();
  const FIntPoint Mip0 = AssetHiveMaskMaterials::GetMip0Size(Texture);
  TestEqual(TEXT("Density uses the built Mip0, not the larger source image"), Mip0, FIntPoint(1024, 512));

  auto* Mesh = NewObject<UStaticMesh>();
  Mesh->AddSourceModel();
  Mesh->GetStaticMaterials().Add(FStaticMaterial(nullptr, TEXT("Wall"), TEXT("Wall")));
  FMeshDescription Description;
  FStaticMeshAttributes Attributes(Description);
  Attributes.Register();
  auto UVs = Attributes.GetVertexInstanceUVs();
  UVs.SetNumChannels(1);
  const auto Group = Description.CreatePolygonGroup();
  Attributes.GetPolygonGroupMaterialSlotNames()[Group] = TEXT("Wall");
  TArray<FVertexInstanceID> Corners;
  for (int32 K = 0; K < 3; ++K) {
    const auto Vertex = Description.CreateVertex();
    Attributes.GetVertexPositions()[Vertex] = FVector3f(K == 1 ? 100 : 0, K == 2 ? 100 : 0, 0);
    const auto Corner = Description.CreateVertexInstance(Vertex);
    UVs.Set(Corner, 0, FVector2f(K == 1 ? 1 : 0, K == 2 ? 1 : 0));
    Corners.Add(Corner);
  }
  Description.CreateTriangle(Group, Corners);
  Mesh->CreateMeshDescription(0, MoveTemp(Description));
  Mesh->CommitMeshDescription(0);
  AssetHiveMaskMaterials::FConfig Config;
  Config.MaskUV = 0;
  AssetHiveMaskMaterials::FLayer Layer;
  Layer.UVSet = 0;
  Layer.BCR = Texture;
  Config.Layers.Add(TEXT("R"), Layer);
  FString Error;
  if (!TestTrue(TEXT("Measure a one-meter UV span"), AssetHiveMaskMaterials::MeasureTiling(Config, {Mesh}, {}, 1, 1, Error))) {
    AddError(Error);
    return false;
  }
  TestTrue(TEXT("1024px Mip0 X yields 768 px/m"), FMath::IsNearlyEqual(Config.Layers[TEXT("R")].Tiling.R, 0.75f));
  TestTrue(TEXT("512px Mip0 Y yields 768 px/m"), FMath::IsNearlyEqual(Config.Layers[TEXT("R")].Tiling.G, 1.5f));
  Texture->MaxTextureSize = 512;
  Texture->PostEditChange();
  if (!TestTrue(TEXT("Rebuild and measure again"), AssetHiveMaskMaterials::MeasureTiling(Config, {Mesh}, {}, 1, 1, Error))) return false;
  TestTrue(TEXT("Rebuilt 512px Mip0 X preserves 768 px/m"), FMath::IsNearlyEqual(Config.Layers[TEXT("R")].Tiling.R, 1.5f));
  TestTrue(TEXT("Rebuilt 256px Mip0 Y preserves 768 px/m"), FMath::IsNearlyEqual(Config.Layers[TEXT("R")].Tiling.G, 3.0f));
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveUniqueModelFilesTest,
    "AssetHive.Import.UniqueModelFiles",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveUniqueModelFilesTest::RunTest(const FString &Parameters) {
  const FString Root = FPaths::ProjectSavedDir() / TEXT("AssetHiveModelTest") /
                       FGuid::NewGuid().ToString(EGuidFormats::Digits);
  const FString First = Root / TEXT("A/Wall.fbx");
  const FString Second = Root / TEXT("B/Wall.fbx");
  const FString Lod = Root / TEXT("A/Wall_LOD1.fbx");
  ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Root, false, true); };
  TArray<TSharedPtr<FJsonValue>> Files;
  TMap<FString, FString> Variants;
  for (const FString &File : {First, Second, Lod}) {
    IFileManager::Get().MakeDirectory(*FPaths::GetPath(File), true);
    if (!TestTrue(TEXT("创建测试模型路径"), FFileHelper::SaveStringToFile(TEXT("test"), *File))) {
      return false;
    }
    Variants.Add(NormalizeModelSourceKey(File), TEXT("01"));
    Files.Add(MakeShared<FJsonValueString>(File));
  }
  Files.Add(MakeShared<FJsonValueString>(First));
  const auto Unique = CollectUniqueModelFiles(Files, Variants);
  TestTrue(TEXT("相同文件只保留首次，同名独立文件和 LOD 均保留原顺序"),
           Unique == TArray<FString>({First, Second, Lod}));
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveAssetIdNamingTest,
    "AssetHive.Import.AssetIdNaming",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveAssetIdNamingTest::RunTest(const FString &Parameters) {
  {
    const auto Plant = MakeShared<FJsonObject>();
    Plant->SetStringField(TEXT("assetFolderName"), TEXT("Fern_1234567"));
    Plant->SetArrayField(TEXT("standardAssetTags"), {MakeShared<FJsonValueString>(TEXT("ThirdParty"))});
    Plant->SetStringField(TEXT("plantCategory"), TEXT("Shrub"));
    Plant->SetStringField(TEXT("plantSyntheticWind"), TEXT("grass"));
    FString Error;
    const FString Root = TEXT("/Game/__AssetHiveTesting/Vegetation");
    const auto Resolve = [&]() { return ResolveNaniteFoliageFolder(Plant, Root, Error); };
    TestEqual(TEXT("NF uses category before wind"), Resolve(), Root / TEXT("Bush/ThirdParty/Fern_1234567"));
    Plant->SetStringField(TEXT("plantCategory"), TEXT(""));
    Plant->SetStringField(TEXT("plantSyntheticWind"), TEXT("tree"));
    TestEqual(TEXT("NF uses wind to fill missing category"), Resolve(), Root / TEXT("Tree/ThirdParty/Fern_1234567"));
    Plant->SetArrayField(TEXT("standardAssetTags"), {MakeShared<FJsonValueString>(TEXT("Grass"))});
    Plant->SetArrayField(TEXT("zionTags"), {MakeShared<FJsonValueString>(TEXT("Zion"))});
    Plant->SetStringField(TEXT("zionSubfolder"), TEXT("ZG"));
    TestEqual(TEXT("Zion standard subtype and region"), Resolve(), Root / TEXT("Grass/ZG/Fern_1234567"));
    Plant->SetArrayField(TEXT("standardAssetTags"), {MakeShared<FJsonValueString>(TEXT("MicroFoliage"))});
    TestTrue(TEXT("Micro cannot use NF"), Resolve().IsEmpty() && !Error.IsEmpty());
    Plant->SetArrayField(TEXT("standardAssetTags"), {MakeShared<FJsonValueString>(TEXT("Temp")), MakeShared<FJsonValueString>(TEXT("Tree"))});
    TestTrue(TEXT("Temp cannot use NF"), Resolve().IsEmpty() && !Error.IsEmpty());
  }
  TestEqual(TEXT("Bridge VAR1 becomes 01"), NormalizeModelVariantKey(TEXT("VAR1")), FString(TEXT("01")));
  TestEqual(TEXT("A cut variant preserves the two-digit source number"), NormalizeModelVariantKey(TEXT("VAR1_OPAQUE")), FString(TEXT("01OPAQUE")));
  TestEqual(TEXT("Bridge Variation_12 becomes 12"), NormalizeModelVariantKey(TEXT("Variation_12")), FString(TEXT("12")));
  auto BuildStemForTag = [](const TCHAR *Tag) {
    TArray<FString> Tags;
    if (Tag && *Tag) {
      Tags.Add(FString(Tag));
    }
    return BuildEnvironmentObjectStem(
        ResolveEnvironmentAssetProfile(Tags), TEXT("WoodenBox"),
        TEXT("abc123"));
  };

  TestEqual(TEXT("Props uses standard naming"),
            BuildStemForTag(TEXT("Props")),
            FString(TEXT("Env_Props_WoodenBox_abc123")));
  TestEqual(TEXT("Destructible uses standard naming"),
            BuildStemForTag(TEXT("Destructible")),
            FString(TEXT("Env_Destructible_WoodenBox_abc123")));
  TestEqual(TEXT("Kits keeps legacy naming"),
            BuildStemForTag(TEXT("Kits")),
            FString(TEXT("Env_Kit_WoodenBox_abc123")));
  for (const TCHAR* Tag : {TEXT("Kits"), TEXT("Destructible"), TEXT("Props"), TEXT("Dressing"), TEXT("Megascans")}) {
    auto Profile = ApplyThirdPartyLegacyNaming(ResolveEnvironmentAssetProfile({Tag}), {Tag});
    const FString Before = BuildEnvironmentObjectStem(Profile, TEXT("Wall"), TEXT("id123"));
    const FString Folder = Profile.FolderName;
    const FString Type = Profile.TypeKey;
    ApplyMaskMaterialMode(Profile);
    TestEqual(TEXT("Channel mode preserves classification naming"), BuildEnvironmentObjectStem(Profile, TEXT("Wall"), TEXT("id123")), Before);
    TestEqual(TEXT("Channel mode preserves classification folder"), Profile.FolderName, Folder);
    TestEqual(TEXT("Channel mode preserves material classification"), Profile.TypeKey, Type);
    TestTrue(TEXT("Channel mode still uses Mask material processing"), Profile.bMask);
    TestFalse(TEXT("Channel mode does not use the opacity base family"), Profile.bBaseFamily);
  }
  TestEqual(TEXT("旧 MEGA 不再决定分类命名"),
            BuildStemForTag(TEXT("MEGA")),
            FString(TEXT("Env_WoodenBox_abc123")));
  TestEqual(TEXT("PBRMAX keeps legacy naming"),
            BuildStemForTag(TEXT("PBRMAX")),
            FString(TEXT("Env_WoodenBox_abc123")));
  TestEqual(TEXT("Dressing keeps legacy naming"),
            BuildStemForTag(TEXT("Dressing")),
            FString(TEXT("Env_WoodenBox_abc123")));

  const FString MegascansStem = BuildStemForTag(TEXT("Megascans"));
  TestEqual(TEXT("Megascans uses tag and asset ID only"), MegascansStem,
            FString(TEXT("Env_abc123")));

  // 第三方目录（2026-10-27 修订）：Megascans / PBRMAX 不再是标准 Asset Tag，统一收成
  // ThirdParty；第三方资产在**原本导出路径**末尾追加一层 ThirdParty
  // （3D Assets → Objects/ThirdParty，3D Plants → Vegetation/Grass/ThirdParty，
  //  Surface → TilableTex/ThirdParty，Decal → Decal/ThirdParty）。
  // Temp 走独立的 Temp 分类（2026-10-28），与第三方层互斥且优先。
  {
    auto MakeTags = [](const TCHAR *First, const TCHAR *Second = nullptr) {
      TArray<FString> Tags;
      if (First) {
        Tags.Add(First);
      }
      if (Second) {
        Tags.Add(Second);
      }
      return Tags;
    };
    // Temp 子目录（2026-10-28）：Temp 资产在各自分类目录下再建一层 Temp；
    // 非 Temp 与 Zion 资产不改分类目录。
    TestEqual(TEXT("Temp + Kits 落 Kit/Temp"),
              ResolveTempCategoryFolder(
                  ResolveEnvironmentAssetProfile(MakeTags(TEXT("Kits"))).FolderName,
                  true, false),
              FString(TEXT("Kit/Temp")));
    TestEqual(TEXT("Temp + Props 落 Props/Temp"),
              ResolveTempCategoryFolder(TEXT("Props"), true, false),
              FString(TEXT("Props/Temp")));
    TestEqual(TEXT("Temp + Objects（Dressing/第三方）落 Objects/Temp"),
              ResolveTempCategoryFolder(TEXT("Objects"), true, false),
              FString(TEXT("Objects/Temp")));
    TestEqual(TEXT("Temp + 旧 MEGA 落 Objects/Temp"),
              ResolveTempCategoryFolder(ResolveEnvironmentAssetProfile(MakeTags(TEXT("MEGA"))).FolderName, true, false),
              FString(TEXT("Objects/Temp")));
    TestEqual(TEXT("Temp + Destructible 落 Destructible/Temp"),
              ResolveTempCategoryFolder(TEXT("Destructible"), true, false),
              FString(TEXT("Destructible/Temp")));
    TestEqual(TEXT("空分类 + Temp 直接落 Temp"),
              ResolveTempCategoryFolder(FString(), true, false),
              FString(TEXT("Temp")));
    TestEqual(TEXT("非 Temp 资产分类目录不变"),
              ResolveTempCategoryFolder(TEXT("Objects"), false, false),
              FString(TEXT("Objects")));
    TestEqual(TEXT("Zion 资产不参与 Temp 子目录"),
              ResolveTempCategoryFolder(TEXT("Objects"), true, true),
              FString(TEXT("Objects")));

    // 第三方判定：标准标签 ThirdParty（含写法变体）与旧来源标记都算第三方。
    TestTrue(TEXT("ThirdParty 标准标签判定为第三方资产"),
             IsThirdPartyAsset(MakeTags(TEXT("ThirdParty"))));
    TestTrue(TEXT("第三方中文标签判定为第三方资产"),
             IsThirdPartyAsset(MakeTags(TEXT("第三方"))));
    TestTrue(TEXT("ThirdParty 写法变体也识别"),
             IsThirdPartyAsset(MakeTags(TEXT("third party"))));
    TestTrue(TEXT("旧 Megascans 来源标记判定为第三方资产"),
             IsThirdPartyAsset(MakeTags(TEXT("Megascans"))));
    TestTrue(TEXT("旧 PBRMAX 来源标记判定为第三方资产"),
             IsThirdPartyAsset(MakeTags(TEXT("PBRMAX"))));
    TestFalse(TEXT("Dressing 不是第三方资产"),
              IsThirdPartyAsset(MakeTags(TEXT("Dressing"))));

    // 第三方 Props（2026-10-28）：按 Objects 档分类，目录再由 ThirdParty 层表达；
    // 普通 Props（非第三方）仍走 Props 档。
    const FEnvironmentAssetProfile ThirdPartyPropsProfile =
        ResolveEnvironmentAssetProfile(
            MakeTags(TEXT("Props"), TEXT("ThirdParty")));
    TestEqual(TEXT("第三方 Props 落 Objects 分类"),
              ThirdPartyPropsProfile.FolderName, FString(TEXT("Objects")));
    TestTrue(TEXT("第三方 Props 使用高分辨率预设"),
             ThirdPartyPropsProfile.bHighResPreset);
    TestTrue(TEXT("第三方 Props 不带 Prop 命名段"),
             ThirdPartyPropsProfile.TypePrefix.IsEmpty());
    TestEqual(TEXT("第三方 Props 按 Dressing 档分类"), ThirdPartyPropsProfile.TypeKey,
              FString(TEXT("Dressing")));
    // 命名与 Dressing 一致：即使来源标记里有 Megascans，也保留资产名（不退回"只用 ID"）。
    TArray<FString> ThirdPartyPropsMergedTags;
    ThirdPartyPropsMergedTags.Add(TEXT("Props"));
    ThirdPartyPropsMergedTags.Add(TEXT("ThirdParty"));
    ThirdPartyPropsMergedTags.Add(TEXT("megascans"));
    TestEqual(TEXT("第三方 Props 命名按 Dressing（保留资产名）"),
              BuildEnvironmentObjectStem(
                  ApplyThirdPartyLegacyNaming(ThirdPartyPropsProfile,
                                              ThirdPartyPropsMergedTags),
                  TEXT("Bucket"), TEXT("abc123")),
              FString(TEXT("Env_Bucket_abc123")));
    TestEqual(TEXT("非第三方 Props 仍落 Props 分类"),
              ResolveEnvironmentAssetProfile(MakeTags(TEXT("Props"))).FolderName,
              FString(TEXT("Props")));

    // 旧载荷：标准标签只有 Props、来源标记在 tags 里时，补 ThirdParty 后同样走 Objects。
    TArray<FString> LegacyThirdPartyPropsProfileTags;
    LegacyThirdPartyPropsProfileTags.Add(TEXT("Props"));
    AddThirdPartyMarkerIfNeeded(MakeTags(TEXT("Props"), TEXT("pbrmax")),
                                LegacyThirdPartyPropsProfileTags);
    TestEqual(TEXT("来源标记补齐后第三方 Props 也落 Objects"),
              ResolveEnvironmentAssetProfile(LegacyThirdPartyPropsProfileTags)
                  .FolderName,
              FString(TEXT("Objects")));
    TArray<FString> PlainPropsProfileTags;
    PlainPropsProfileTags.Add(TEXT("Props"));
    AddThirdPartyMarkerIfNeeded(MakeTags(TEXT("Props")),
                                PlainPropsProfileTags);
    TestEqual(TEXT("没有第三方来源时不补标记（仍 Props）"),
              ResolveEnvironmentAssetProfile(PlainPropsProfileTags).FolderName,
              FString(TEXT("Props")));

    // 第三方 + Kits / Destructible / MEGA（2026-10-28 定稿）：同样按 Dressing 档 →
    // Objects（再追加 ThirdParty 层），不带分类前缀、使用高分辨率预设。
    TArray<FString> ThirdPartyKitTags;
    ThirdPartyKitTags.Add(TEXT("Kits"));
    ThirdPartyKitTags.Add(TEXT("ThirdParty"));
    const FEnvironmentAssetProfile ThirdPartyKitProfile =
        ResolveEnvironmentAssetProfile(ThirdPartyKitTags);
    TestEqual(TEXT("第三方 Kits 落 Objects 分类"), ThirdPartyKitProfile.FolderName,
              FString(TEXT("Objects")));
    TestTrue(TEXT("第三方 Kits 不带 Kit 命名段"),
             ThirdPartyKitProfile.TypePrefix.IsEmpty());
    TestTrue(TEXT("第三方 Kits 使用高分辨率预设"),
             ThirdPartyKitProfile.bHighResPreset);
    TArray<FString> ThirdPartyDestructibleTags;
    ThirdPartyDestructibleTags.Add(TEXT("Destructible"));
    ThirdPartyDestructibleTags.Add(TEXT("ThirdParty"));
    const FEnvironmentAssetProfile ThirdPartyDestructibleProfile =
        ResolveEnvironmentAssetProfile(ThirdPartyDestructibleTags);
    TestEqual(TEXT("第三方 Destructible 落 Objects 分类"),
              ThirdPartyDestructibleProfile.FolderName, FString(TEXT("Objects")));
    TestTrue(TEXT("第三方 Destructible 不带 Dest 命名段"),
             ThirdPartyDestructibleProfile.TypePrefix.IsEmpty());
    TArray<FString> ThirdPartyMegaTags;
    ThirdPartyMegaTags.Add(TEXT("MEGA"));
    ThirdPartyMegaTags.Add(TEXT("ThirdParty"));
    const FEnvironmentAssetProfile ThirdPartyMegaProfile =
        ResolveEnvironmentAssetProfile(ThirdPartyMegaTags);
    TestEqual(TEXT("第三方 MEGA 落 Objects 分类"), ThirdPartyMegaProfile.FolderName,
              FString(TEXT("Objects")));
    TestFalse(TEXT("第三方 MEGA 不再标记 bMask"), ThirdPartyMegaProfile.bMask);
    TestEqual(TEXT("第三方 Kits 命名按 Dressing（Env_<名>_<ID>）"),
              BuildEnvironmentObjectStem(ThirdPartyKitProfile, TEXT("Bucket"),
                                         TEXT("abc123")),
              FString(TEXT("Env_Bucket_abc123")));
    TestEqual(TEXT("Kits 标签落 Kit 分类目录"),
              ResolveEnvironmentAssetProfile(MakeTags(TEXT("Kits"))).FolderName,
              FString(TEXT("Kit")));
    TestEqual(TEXT("Kit 标签落 Kit 分类目录"),
              ResolveEnvironmentAssetProfile(MakeTags(TEXT("Kit"))).FolderName,
              FString(TEXT("Kit")));
    TestEqual(TEXT("旧 MEGA 回到默认 Objects 分类"),
              ResolveEnvironmentAssetProfile(MakeTags(TEXT("MEGA"))).FolderName,
              FString(TEXT("Objects")));

    TArray<FString> TempPropsTags;
    TempPropsTags.Add(TEXT("Props"));
    TempPropsTags.Add(TEXT("Temp"));
    const FEnvironmentAssetProfile TempPropsProfile =
        ResolveEnvironmentAssetProfile(TempPropsTags);
    TestEqual(TEXT("Temp + Props 分类档仍为 Props"), TempPropsProfile.TypeKey,
              FString(TEXT("Props")));
    TestEqual(TEXT("Temp + Props 分类目录为 Props"),
              TempPropsProfile.FolderName, FString(TEXT("Props")));
    TestEqual(TEXT("临时件后缀在序号前"), BuildEnvironmentObjectStem(TempPropsProfile, TEXT("Box"), TEXT("id"), TEXT("Temp_Box")), FString(TEXT("Env_Props_Box_Temp")));
    TestEqual(TEXT("旧临时件名称可重导"), LegacyEnvironmentStem(TempPropsProfile, TEXT("Box"), TEXT("id"), TEXT("Temp_Box")), FString(TEXT("Env_Temp_Prop_Box")));
    TestEqual(TEXT("自然陈设"), ResolveEnvironmentAssetProfile(MakeTags(TEXT("Nature"))).FolderName, FString(TEXT("Nature")));
    TestEqual(TEXT("定位旧 Props/Temp"),
              ResolveTempCategoryFolder(TEXT("Props"), TempPropsProfile.bTemp,
                                        false),
              FString(TEXT("Props/Temp")));
    TestTrue(TEXT("Temp 资产带 Temp 标记"), TempPropsProfile.bTemp);

    // 目录拼接：追加在原本路径末尾；空分类时 ThirdParty 直接作为分类目录。
    TestEqual(TEXT("3D Assets 第三方目录为 Objects/ThirdParty"),
              ResolveThirdPartyCategoryFolder(TEXT("Objects"), true, false,
                                              false),
              FString(TEXT("Objects/ThirdParty")));
    TestEqual(TEXT("3D Plants 第三方目录为 Grass/ThirdParty"),
              ResolveThirdPartyCategoryFolder(TEXT("Grass"), true, false,
                                              false),
              FString(TEXT("Grass/ThirdParty")));
    TestEqual(TEXT("Surface 第三方目录为 TilableTex/ThirdParty"),
              ResolveThirdPartyCategoryFolder(TEXT("TilableTex"), true, false,
                                              false),
              FString(TEXT("TilableTex/ThirdParty")));
    TestEqual(TEXT("Decal 第三方目录为 Decal/ThirdParty"),
              ResolveThirdPartyCategoryFolder(TEXT("Decal"), true, false,
                                              false),
              FString(TEXT("Decal/ThirdParty")));
    TestEqual(TEXT("空分类时以 ThirdParty 作为分类目录"),
              ResolveThirdPartyCategoryFolder(FString(), true, false, false),
              FString(TEXT("ThirdParty")));
    TestEqual(TEXT("非第三方资产不改目录"),
              ResolveThirdPartyCategoryFolder(TEXT("Objects"), false, false,
                                              false),
              FString(TEXT("Objects")));
    TestEqual(TEXT("Zion 资产不追加第三方目录"),
              ResolveThirdPartyCategoryFolder(TEXT("Objects"), true, true,
                                              false),
              FString(TEXT("Objects")));
    TestEqual(TEXT("Temp 资产不追加第三方目录"),
              ResolveThirdPartyCategoryFolder(TEXT("Objects/Temp"), true, false,
                                              true),
              FString(TEXT("Objects/Temp")));

    // 减面档位与 tag 规则对齐（2026-10-29 定稿）：
    //   第三方 asset tag（ThirdParty / Megascans / PBRMAX）统一走 Dressing 档；
    //   只有非第三方资产才按 Props/Kits/MEGA/Destructible 分档；
    //   取不到固定档的一律 Dressing 兜底（单边 ≥5m 55 万、否则 30 万）。
    TestTrue(TEXT("第三方资产即使带 Props 也走 Dressing 档"),
             ShouldApplyDressingTriangleBudget(
                 true, true, UAssetHiveSettings::GetAsset3DPropsMaxLOD0Triangles()));
    TestTrue(TEXT("第三方资产带 Kits 也走 Dressing 档"),
             ShouldApplyDressingTriangleBudget(
                 true, true, UAssetHiveSettings::GetAsset3DKitsMaxLOD0Triangles()));
    TestFalse(TEXT("非第三方 Props 吃自己的固定档"),
              ShouldApplyDressingTriangleBudget(
                  true, false,
                  UAssetHiveSettings::GetAsset3DPropsMaxLOD0Triangles()));
    TestFalse(TEXT("非第三方 Kits 吃自己的固定档"),
              ShouldApplyDressingTriangleBudget(
                  true, false,
                  UAssetHiveSettings::GetAsset3DKitsMaxLOD0Triangles()));
    TestTrue(TEXT("无固定档的资产按 Dressing 兜底"),
             ShouldApplyDressingTriangleBudget(true, false, 0));
    TestFalse(TEXT("非 3D 资产不套减面档"),
              ShouldApplyDressingTriangleBudget(false, false, 0));
    // 固定档由 tag 推导（顺序：Kits → Destructible → Props）。
    TestEqual(TEXT("Props 固定档 15 万"),
              ResolveFixedTriangleBudgetFromTags(MakeTags(TEXT("Props"))),
              UAssetHiveSettings::GetAsset3DPropsMaxLOD0Triangles());
    TestEqual(TEXT("Kits 固定档 10 万"),
              ResolveFixedTriangleBudgetFromTags(MakeTags(TEXT("Kits"))),
              UAssetHiveSettings::GetAsset3DKitsMaxLOD0Triangles());
    TestEqual(TEXT("旧 MEGA 不再覆盖分类预算"),
              ResolveFixedTriangleBudgetFromTags(MakeTags(TEXT("MEGA"))), 0);
    TestEqual(TEXT("Destructible 固定档 10 万"),
              ResolveFixedTriangleBudgetFromTags(MakeTags(TEXT("Destructible"))),
              UAssetHiveSettings::GetAsset3DDestructibleMaxLOD0Triangles());
    TestEqual(TEXT("旧 MEGA 不影响 Props 预算"), ResolveFixedTriangleBudgetFromTags(
                                           MakeTags(TEXT("MEGA"), TEXT("Props"))),
              UAssetHiveSettings::GetAsset3DPropsMaxLOD0Triangles());
    TestEqual(TEXT("Dressing 没有固定档（走兜底）"),
              ResolveFixedTriangleBudgetFromTags(MakeTags(TEXT("Dressing"))), 0);
    TestEqual(TEXT("无分类标签没有固定档（走兜底）"),
              ResolveFixedTriangleBudgetFromTags(TArray<FString>()), 0);
    // 第三方 + Props：profile 折叠成 Dressing 档；tag 判定也确认是第三方。
    TArray<FString> ThirdPartyPropsTags;
    ThirdPartyPropsTags.Add(TEXT("Props"));
    ThirdPartyPropsTags.Add(TEXT("ThirdParty"));
    TestEqual(TEXT("第三方 Props 折叠成 Dressing 档"),
              ResolveEnvironmentAssetProfile(ThirdPartyPropsTags).TypeKey,
              FString(TEXT("Dressing")));
    TestTrue(TEXT("Props + ThirdParty 判定为第三方资产"),
             IsThirdPartyAsset(ThirdPartyPropsTags));
    TestFalse(TEXT("纯 Props 不算第三方资产"),
              IsThirdPartyAsset(MakeTags(TEXT("Props"))));
    // zionTags 解析：空对象不算 Zion，非空即算。
    const TSharedPtr<FJsonObject> PlainAssetObject = MakeShared<FJsonObject>();
    TestFalse(TEXT("无 zionTags 的不是 Zion 资产"),
              HasZionTaggedAsset(PlainAssetObject));
    const TSharedPtr<FJsonObject> ZionAssetObject = MakeShared<FJsonObject>();
    TArray<TSharedPtr<FJsonValue>> ZionTagValues;
    ZionTagValues.Add(MakeShared<FJsonValueString>(TEXT("zion")));
    ZionAssetObject->SetArrayField(TEXT("zionTags"), ZionTagValues);
    TestTrue(TEXT("zionTags 非空的是 Zion 资产"),
             HasZionTaggedAsset(ZionAssetObject));

    // 命名沿用旧规则（2026-10-27）：ThirdParty 只作目录层，不进对象名。
    // Megascans 来源的 3D 资产仍按"只用资产 ID"命名；其它第三方来源保留资产名。
    const FEnvironmentAssetProfile ThirdPartyProfile =
        ApplyThirdPartyLegacyNaming(
            ResolveEnvironmentAssetProfile(MakeTags(TEXT("ThirdParty"))),
            MakeTags(TEXT("ThirdParty"), TEXT("megascans")));
    TestEqual(TEXT("Megascans 来源的第三方资产仍只用资产 ID 命名"),
              BuildEnvironmentObjectStem(ThirdPartyProfile, TEXT("Bucket"),
                                         TEXT("abc123")),
              FString(TEXT("Env_abc123")));
    const FEnvironmentAssetProfile PbrMaxThirdPartyProfile =
        ApplyThirdPartyLegacyNaming(
            ResolveEnvironmentAssetProfile(MakeTags(TEXT("ThirdParty"))),
            MakeTags(TEXT("ThirdParty"), TEXT("pbrmax")));
    TestEqual(TEXT("PBRMAX 来源的第三方资产保留资产名"),
              BuildEnvironmentObjectStem(PbrMaxThirdPartyProfile,
                                         TEXT("Bucket"), TEXT("abc123")),
              FString(TEXT("Env_Bucket_abc123")));

    // 扫描面数预算：ThirdParty 标签与旧来源标记都按 Dressing 预算处理。
    TestTrue(TEXT("ThirdParty 计入扫描预算"),
             IsScanSourceTags(MakeTags(TEXT("ThirdParty"))));
    TestTrue(TEXT("Megascans 来源计入扫描预算"),
             IsScanSourceTags(MakeTags(TEXT("Megascans"))));
    TestTrue(TEXT("PBRMAX 来源计入扫描预算"),
             IsScanSourceTags(MakeTags(TEXT("PBRMAX"))));
    TestFalse(TEXT("Dressing 不计入扫描预算"),
              IsScanSourceTags(MakeTags(TEXT("Dressing"))));
  }

  // 分类只认标准 Asset Tag（2026-10-21 修复）：导出侧 job 的 tags 里混有 assetType /
  // category 派生词（3D 资产的 "props"），并入分类会把 Megascans / PBRMAX 资产误判成
  // Props 档 —— 预算降档（次要贴图 1024）、对象名带 Prop、落 Props/ 目录，且 ORM 等
  // 次要贴图因 <2048 无法开 VT（UE 警告 "expects texture to be Virtual"）。
  {
    auto MakeJobAsset = [](const TArray<FString> &StandardTags,
                           const TArray<FString> &DerivedTags) {
      auto JobAsset = MakeShared<FJsonObject>();
      TArray<TSharedPtr<FJsonValue>> StandardValues;
      for (const FString &Tag : StandardTags) {
        StandardValues.Add(MakeShared<FJsonValueString>(Tag));
      }
      JobAsset->SetArrayField(TEXT("standardAssetTags"), StandardValues);
      TArray<TSharedPtr<FJsonValue>> DerivedValues;
      for (const FString &Tag : DerivedTags) {
        DerivedValues.Add(MakeShared<FJsonValueString>(Tag));
      }
      JobAsset->SetArrayField(TEXT("tags"), DerivedValues);
      return JobAsset;
    };
    TArray<FString> StandardPbrMax;
    StandardPbrMax.Add(TEXT("PBRMAX"));
    TArray<FString> DerivedTags;
    DerivedTags.Add(TEXT("3d assets"));
    DerivedTags.Add(TEXT("3d"));
    DerivedTags.Add(TEXT("props"));
    DerivedTags.Add(TEXT("pbrmax"));
    TArray<FString> MergedTags;
    CollectAssetTags(MakeJobAsset(StandardPbrMax, DerivedTags), MergedTags);
    TArray<FString> ProfileTags;
    CollectEnvironmentProfileTags(MakeJobAsset(StandardPbrMax, DerivedTags),
                                  MergedTags, ProfileTags);
    const FEnvironmentAssetProfile PbrMaxProfile =
        ResolveEnvironmentAssetProfile(ProfileTags);
    TestEqual(TEXT("PBRMAX 资产不被派生的 props 标签带偏（目录仍为 Objects）"),
              PbrMaxProfile.FolderName, FString(TEXT("Objects")));
    TestTrue(TEXT("PBRMAX 资产保持高分辨率预设"),
             PbrMaxProfile.bHighResPreset);
    TestTrue(TEXT("PBRMAX 资产不带 Prop 命名段"),
             PbrMaxProfile.TypePrefix.IsEmpty());

    // 老载荷：没有 standardAssetTags 时退回合并标签（保持原兜底行为）。
    TArray<FString> NoStandardTags;
    TArray<FString> LegacyMerged;
    CollectAssetTags(MakeJobAsset(NoStandardTags, DerivedTags), LegacyMerged);
    TArray<FString> LegacyProfileTags;
    CollectEnvironmentProfileTags(MakeJobAsset(NoStandardTags, DerivedTags),
                                  LegacyMerged, LegacyProfileTags);
    TestEqual(TEXT("老载荷的 pbrmax 来源使 props 落到第三方 Objects 目录"),
              ResolveEnvironmentAssetProfile(LegacyProfileTags).FolderName,
              FString(TEXT("Objects")));

    // Temp 是叠加标记：即使只写在 tags 里也必须保留，否则 Temp 目录/前缀会失效。
    TArray<FString> TempDerived;
    TempDerived.Add(TEXT("3d"));
    TempDerived.Add(TEXT("Temp"));
    TArray<FString> TempStandard;
    TempStandard.Add(TEXT("PBRMAX"));
    TArray<FString> TempMerged;
    CollectAssetTags(MakeJobAsset(TempStandard, TempDerived), TempMerged);
    TArray<FString> TempProfileTags;
    CollectEnvironmentProfileTags(MakeJobAsset(TempStandard, TempDerived),
                                  TempMerged, TempProfileTags);
    const FEnvironmentAssetProfile TempPbrMaxProfile =
        ResolveEnvironmentAssetProfile(TempProfileTags);
    TestTrue(TEXT("Temp 标记在只出现在 tags 时仍生效"),
             TempPbrMaxProfile.bTemp);
    TestEqual(TEXT("Temp 资产落分类下的 Temp 子目录（Objects/Temp）"),
              ResolveTempCategoryFolder(TEXT("Objects"), TempPbrMaxProfile.bTemp,
                                        false),
              FString(TEXT("Objects/Temp")));
  }
  // 资产名自带 Env_ 前缀时不得再拼一次（Zion 资产目录里常见 "Env_diaodeng"）。
  TestEqual(TEXT("Asset name with Env_ prefix is not double-prefixed"),
            BuildEnvironmentObjectStem(ResolveEnvironmentAssetProfile(TArray<FString>()),
                                       TEXT("Env_diaodeng"), TEXT("y2nmajx")),
            FString(TEXT("Env_diaodeng_y2nmajx")));
  TestEqual(TEXT("Lowercase env_ prefix is also de-duplicated"),
            BuildEnvironmentObjectStem(ResolveEnvironmentAssetProfile(TArray<FString>()),
                                       TEXT("env_diaodeng"), TEXT("y2nmajx")),
            FString(TEXT("Env_diaodeng_y2nmajx")));
  TestEqual(TEXT("Megascans mesh drops display name"),
            FString::Printf(TEXT("SM_%s_%s"), *MegascansStem, TEXT("01")),
            FString(TEXT("SM_Env_abc123_01")));
  TestEqual(TEXT("Megascans single-group material instance omits group id"),
            BuildEnvironmentAssetMaterialName(MegascansStem, 1, false,
                                               TEXT("01")),
            FString(TEXT("MI_Env_abc123_01")));
  TestEqual(TEXT("Megascans multi-group material instance keeps group id"),
            BuildEnvironmentAssetMaterialName(MegascansStem, 2, true,
                                               TEXT("01")),
            FString(TEXT("MI_Env_abc123_002_01")));

  TestEqual(TEXT("Zion grass mesh uses Foliage and the original variant number"),
            BuildPlantMeshName(TEXT("baimangcao_bukaihua"), TEXT("01")),
            FString(TEXT("SM_Env_Foliage_baimangcao_bukaihua_01")));
  TestEqual(TEXT("Plant mesh preserves a letter variant"),
            BuildPlantMeshName(TEXT("Conifer"), TEXT("A")),
            FString(TEXT("SM_Env_Foliage_Conifer_A")));
  TestEqual(TEXT("An unnumbered plant mesh keeps the Foliage prefix"),
            BuildPlantMeshName(TEXT("Conifer"), FString()),
            FString(TEXT("SM_Env_Foliage_Conifer")));
  TestEqual(TEXT("Third-party plant mesh uses Foliage with the library ID"),
            BuildPlantMeshName(TEXT("abc123"), TEXT("01")),
            FString(TEXT("SM_Env_Foliage_abc123_01")));
  const FString ThirdPartyPlantStem = BuildPlantMaterialStem(TEXT("abc123"), FString(), 1, false);
  TestEqual(TEXT("第三方植被 MI 使用与网格相同的库 ID"),
            UAssetHiveSettings::GetPlantMaterialName(ThirdPartyPlantStem, false, false),
            FString(TEXT("MI_Env_Foliage_abc123")));
  for (const TCHAR *Suffix : {TEXT("D"), TEXT("N"), TEXT("ORM"), TEXT("O"), TEXT("SSC")}) {
    TestEqual(TEXT("第三方植被纹理使用与网格相同的库 ID"),
              FString::Printf(TEXT("T_%s_%s"), *ThirdPartyPlantStem, Suffix),
              FString(TEXT("T_Env_Foliage_abc123_")) + Suffix);
  }
  TestEqual(TEXT("第三方裁切 MI 保留库 ID 和 Op 后缀"),
            UAssetHiveSettings::GetPlantMaterialName(ThirdPartyPlantStem, false, true),
            FString(TEXT("MI_Env_Foliage_abc123_Op")));
  TestEqual(TEXT("第三方 Billboard MI 保留库 ID"),
            UAssetHiveSettings::GetPlantMaterialName(ThirdPartyPlantStem, true, false),
            FString(TEXT("MI_Env_Foliage_abc123_Billboard")));
  TestEqual(TEXT("第三方多材质组在库 ID 后追加槽名"),
            BuildPlantMaterialStem(TEXT("abc123"), TEXT("Branch"), 2, true),
            FString(TEXT("Env_Foliage_abc123_Branch")));
  TestEqual(TEXT("第三方未命名材质组在库 ID 后追加组号"),
            BuildPlantMaterialStem(TEXT("abc123"), FString(), 2, true),
            FString(TEXT("Env_Foliage_abc123_002")));
  const FString SurfaceStem = BuildPlantMaterialStem(TEXT("Conifer"), TEXT("Conifer_Mat"), 1, false);
  TestEqual(TEXT("Zion plant texture name uses the asset name"),
            FString::Printf(TEXT("T_%s_ORM"), *SurfaceStem),
            FString(TEXT("T_Env_Foliage_Conifer_ORM")));
  TestEqual(TEXT("Zion plant material name uses the asset name"),
            UAssetHiveSettings::GetPlantMaterialName(SurfaceStem, false, false),
            FString(TEXT("MI_Env_Foliage_Conifer")));
  TestEqual(TEXT("分组按源材质名区分"), BuildPlantMaterialStem(TEXT("Conifer"), TEXT("Bark"), 2, true),
            FString(TEXT("Env_Foliage_Conifer_Bark")));
  TestEqual(TEXT("未命名的多组保留组号"), BuildPlantMaterialStem(TEXT("Conifer"), FString(), 2, true),
            FString(TEXT("Env_Foliage_Conifer_002")));
  TestEqual(TEXT("Plant texture name uses slot abbreviation"),
            FString::Printf(TEXT("T_%s_%s"), *SurfaceStem, TEXT("D")),
            FString(TEXT("T_Env_Foliage_Conifer_D")));
  TestEqual(TEXT("Plant atlas material name"),
            UAssetHiveSettings::GetPlantMaterialName(
                SurfaceStem, false,
                false),
            FString(TEXT("MI_Env_Foliage_Conifer")));
  TestEqual(TEXT("Plant opaque material name uses _Op suffix"),
            UAssetHiveSettings::GetPlantMaterialName(
                SurfaceStem, false,
                true),
            FString(TEXT("MI_Env_Foliage_Conifer_Op")));
  TestEqual(TEXT("Plant billboard material keeps prefix"),
            UAssetHiveSettings::GetPlantMaterialName(
                SurfaceStem, true,
                false),
            FString(TEXT("MI_Env_Foliage_Conifer_Billboard")));

  TMap<UStaticMesh *, FString> OpaqueOnlyPlantVariants;
  OpaqueOnlyPlantVariants.Add(nullptr, TEXT("01"));
  TSet<FString> OpaquePlantVariantKeys;
  OpaquePlantVariantKeys.Add(TEXT("01"));
  TestFalse(TEXT("Opaque-only plant skips masked material set"),
            HasMaskedPlantModelVariant(OpaqueOnlyPlantVariants,
                                       OpaquePlantVariantKeys));

  TMap<UStaticMesh *, FString> OpaqueSuffixPlantVariants;
  OpaqueSuffixPlantVariants.Add(nullptr, TEXT("01_OPAQUE"));
  TSet<FString> NoOpaquePlantVariantKeys;
  TestFalse(TEXT("Opaque suffix plant skips masked material set"),
            HasMaskedPlantModelVariant(OpaqueSuffixPlantVariants,
                                       NoOpaquePlantVariantKeys));

  TestEqual(TEXT("Third-party cut plants use the Op representation directory"),
            BuildPlantRepresentationFolder(TEXT("Fern_abc123"), true, true),
            FString(TEXT("Fern_abc123/Op")));
  TestEqual(TEXT("Other cut plants use the _Op folder suffix"),
            BuildPlantRepresentationFolder(TEXT("Fern"), false, true),
            FString(TEXT("Fern_Op")));
  TestEqual(TEXT("Masked and mixed plants keep the asset directory"),
            BuildPlantRepresentationFolder(TEXT("Fern_abc123"), true, false),
            FString(TEXT("Fern_abc123")));
  // 源文件和变体键继续识别内部 OPAQUE 标记；整批裁切才使用 Op 目录。
  {
    auto OpaqueOnlySet = MakeShared<FJsonObject>();
    auto OpaqueVariant = MakeShared<FJsonObject>();
    OpaqueVariant->SetStringField(TEXT("file"), TEXT("D:/Plant/fern_01_OPAQUE.fbx"));
    OpaqueVariant->SetStringField(TEXT("variantKey"), TEXT("01OPAQUE"));
    OpaqueOnlySet->SetArrayField(TEXT("modelVariants"),
                                 {MakeShared<FJsonValueObject>(OpaqueVariant)});
    TestTrue(TEXT("All-cut plant set selects the Op representation"),
             IsOpaquePlantModelSet(OpaqueOnlySet));

    auto OpaqueFlagSet = MakeShared<FJsonObject>();
    auto FlagVariant = MakeShared<FJsonObject>();
    FlagVariant->SetStringField(TEXT("file"), TEXT("D:/Plant/fern_01.fbx"));
    FlagVariant->SetStringField(TEXT("variantKey"), TEXT("01"));
    FlagVariant->SetBoolField(TEXT("opaque"), true);
    OpaqueFlagSet->SetArrayField(TEXT("modelVariants"),
                                 {MakeShared<FJsonValueObject>(FlagVariant)});
    TestTrue(TEXT("Explicit opaque flag also marks the asset folder"),
             IsOpaquePlantModelSet(OpaqueFlagSet));

    auto MixedSet = MakeShared<FJsonObject>();
    auto CutVariant = MakeShared<FJsonObject>();
    CutVariant->SetStringField(TEXT("file"), TEXT("D:/Plant/fern_01_OPAQUE.fbx"));
    CutVariant->SetStringField(TEXT("variantKey"), TEXT("01OPAQUE"));
    auto MaskedVariant = MakeShared<FJsonObject>();
    MaskedVariant->SetStringField(TEXT("file"), TEXT("D:/Plant/fern_02.fbx"));
    MaskedVariant->SetStringField(TEXT("variantKey"), TEXT("02"));
    MixedSet->SetArrayField(
        TEXT("modelVariants"),
        {MakeShared<FJsonValueObject>(CutVariant),
         MakeShared<FJsonValueObject>(MaskedVariant)});
    TestFalse(TEXT("Mixed plant set does not mark the whole asset as Op"),
              IsOpaquePlantModelSet(MixedSet));

    auto LegacySet = MakeShared<FJsonObject>();
    LegacySet->SetArrayField(
        TEXT("modelFiles"),
        {MakeShared<FJsonValueString>(FString(TEXT("D:/Plant/fern_01_OPAQUE.fbx")))});
    TestTrue(TEXT("Legacy payload without modelVariants falls back to file names"),
             IsOpaquePlantModelSet(LegacySet));
  }

  TMap<UStaticMesh *, FString> MaskedFallbackPlantVariants;
  MaskedFallbackPlantVariants.Add(nullptr, TEXT("01"));
  TestTrue(TEXT("Masked fallback plant keeps masked material set"),
           HasMaskedPlantModelVariant(MaskedFallbackPlantVariants,
                                      NoOpaquePlantVariantKeys));

  // 命名模板只对 FBX 原始资产生效：st9（SpeedTree）保持原有命名。
  auto FbxPlantObject = MakeShared<FJsonObject>();
  FbxPlantObject->SetArrayField(
      TEXT("modelFiles"),
      {MakeShared<FJsonValueString>(FString(TEXT("D:/Plant/fern_01.fbx")))});
  TestTrue(TEXT("FBX plant uses the tag naming template"),
           AssetHasFbxPlantModels(FbxPlantObject));

  auto St9PlantObject = MakeShared<FJsonObject>();
  St9PlantObject->SetArrayField(
      TEXT("modelFiles"),
      {MakeShared<FJsonValueString>(FString(TEXT("D:/Plant/tree_01.st9")))});
  TestFalse(TEXT("st9 plant keeps legacy naming"),
            AssetHasFbxPlantModels(St9PlantObject));

  // 3D Plants 导出档案（md §5.2）：路径 / 面数 / Nanite / 碰撞 / 纹理预设。
  const FPlantAssetProfile TreeProfile =
      ResolvePlantAssetProfile({FString(TEXT("Tree"))});
  TestEqual(TEXT("Plant tree folder"), TreeProfile.SubtypeFolder,
            FString(TEXT("Tree")));
  TestEqual(TEXT("Plant tree triangle budget"), TreeProfile.MaxLOD0Triangles,
            100000);
  TestTrue(TEXT("Plant tree uses trunk collision"), TreeProfile.bTrunkCollision);
  TestEqual(TEXT("Plant tree texture size"), TreeProfile.TextureMaxSize, 2048);

  const FPlantAssetProfile BushProfile =
      ResolvePlantAssetProfile({FString(TEXT("Bush"))});
  TestEqual(TEXT("Plant bush triangle budget"), BushProfile.MaxLOD0Triangles,
            35000);
  TestTrue(TEXT("Plant bush manages collision"), BushProfile.bHandleCollision);
  TestFalse(TEXT("Plant bush has no trunk collision"),
            BushProfile.bTrunkCollision);

  const FPlantAssetProfile GrassProfile =
      ResolvePlantAssetProfile({FString(TEXT("Grass"))});
  TestEqual(TEXT("Plant grass triangle budget"), GrassProfile.MaxLOD0Triangles,
            10000);

  const FPlantAssetProfile HeroProfile =
      ResolvePlantAssetProfile({FString(TEXT("HeroFoliage"))});
  TestEqual(TEXT("Hero foliage triangle budget"),
            HeroProfile.MaxLOD0Triangles, 200000);
  TestTrue(TEXT("Hero foliage uses trunk collision"),
           HeroProfile.bTrunkCollision);
  TestEqual(TEXT("Hero foliage texture size"), HeroProfile.TextureMaxSize,
            4096);
  TestEqual(TEXT("Hero trunk normal"), PlantTextureLimit(HeroProfile, EPlantTextureKind::Normal, TEXT("Oak_Trunk"), TEXT("")), 4096);
  TestEqual(TEXT("Hero leaf diffuse"), PlantTextureLimit(HeroProfile, EPlantTextureKind::Diffuse, TEXT("Oak_Leaf"), TEXT("")), 2048);
  TestEqual(TEXT("Hero trunk packed"), PlantTextureLimit(HeroProfile, EPlantTextureKind::ORM, TEXT("Oak_Trunk"), TEXT("")), 2048);

  const FPlantAssetProfile MicroProfile =
      ResolvePlantAssetProfile({FString(TEXT("Micro")), FString(TEXT("Grass"))}, TEXT("Shrub"));
  TestEqual(TEXT("The historical MicroFoliage tag uses the same profile"),
            ResolvePlantAssetProfile({FString(TEXT("MicroFoliage"))}).SubtypeFolder, MicroProfile.SubtypeFolder);
  TestEqual(TEXT("Plant micro folder"), MicroProfile.SubtypeFolder,
            FString(TEXT("Micro")));
  TestEqual(TEXT("Plant micro triangle budget"), MicroProfile.MaxLOD0Triangles,
            10000);
  TestEqual(TEXT("Micro opaque default"), ResolveOpaquePlantTriangleBudget(MicroProfile), 10000);
  TestEqual(TEXT("Micro opaque upper limit"), ResolveOpaquePlantTriangleBudget(MicroProfile, 15000), 10000);
  TestEqual(TEXT("Micro opaque lower request"), ResolveOpaquePlantTriangleBudget(MicroProfile, 8000), 8000);
  TestTrue(TEXT("Plant micro uses static Nanite"), MicroProfile.bNanite);
  TestEqual(TEXT("Plant micro texture size"), MicroProfile.TextureMaxSize,
            1024);
  TestFalse(TEXT("Plant micro disables virtual textures"),
            MicroProfile.bAllowVirtualTexture);

  // 合成 SpeedTree 风（Megascans 3D Plants，2026-10-07）：仅 Megascans 生效，
  // Grass=branch1、Bush=branch1+branch2→UV3、Fern=接触连通簇合并（最多 branch1），
  // 其余资产类型保持不写风数据。
  TestTrue(TEXT("Megascans grass uses branch1 synthetic wind"),
           ResolvePlantAssetProfile({FString(TEXT("Megascans")), FString(TEXT("Grass"))})
                   .SyntheticWind == EPlantSyntheticWind::Branch1);
  TestTrue(TEXT("Megascans bush uses branch1 + branch2 UV3 wind"),
           ResolvePlantAssetProfile({FString(TEXT("Megascans")), FString(TEXT("Bush"))})
                   .SyntheticWind == EPlantSyntheticWind::Branch1Branch2UV3);
  TestTrue(TEXT("Non-Megascans grass keeps no synthetic wind"),
           GrassProfile.SyntheticWind == EPlantSyntheticWind::None);
  TestTrue(TEXT("Non-Megascans bush keeps no synthetic wind"),
           BushProfile.SyntheticWind == EPlantSyntheticWind::None);
  TestTrue(TEXT("Megascans tree keeps no synthetic wind"),
           ResolvePlantAssetProfile({FString(TEXT("Megascans")), FString(TEXT("Tree"))})
                   .SyntheticWind == EPlantSyntheticWind::None);

  // 库分类（category 字段）决定植被落在 Vegetation/Bush 还是 Vegetation/Grass：
  // 灌木类（Shrub/Bush）进 Bush，其余一律进 Grass —— 未识别类别不再留空落到
  // Vegetation 根目录。Megascans 植被的 standardAssetTags 通常只有 "Megascans"，
  // 分档信息只在 category 里，因此类别必须优先于 tag 判断。
  {
    const FPlantAssetProfile ShrubProfile = ResolvePlantAssetProfile(
        {FString(TEXT("Megascans"))}, FString(TEXT("Shrub")));
    TestEqual(TEXT("Shrub category goes to Bush folder"),
              ShrubProfile.SubtypeFolder, FString(TEXT("Bush")));
    TestEqual(TEXT("Shrub category uses bush triangle budget"),
              ShrubProfile.MaxLOD0Triangles, 35000);
    TestTrue(TEXT("Shrub category uses branch1 + branch2 UV3 wind"),
             ShrubProfile.SyntheticWind ==
                 EPlantSyntheticWind::Branch1Branch2UV3);

    // 大小写与连字符写法都要能识别。
    TestEqual(TEXT("Lowercase shrub category also goes to Bush"),
              ResolvePlantAssetProfile({FString(TEXT("Megascans"))},
                                       FString(TEXT("shrub")))
                  .SubtypeFolder,
              FString(TEXT("Bush")));

    // 其余类别一律进 Grass（Fern / Flowering Plant / Garden Plant … 都是非灌木）。
    const TArray<FString> NonShrubCategories = {
        TEXT("Grass"),  TEXT("Fern"),           TEXT("Flowering Plant"),
        TEXT("Garden Plant"), TEXT("Aquatic"),  TEXT("Weed")};
    for (const FString &Category : NonShrubCategories) {
      const FPlantAssetProfile CategoryProfile = ResolvePlantAssetProfile(
          {FString(TEXT("Megascans"))}, Category);
      TestEqual(
          FString::Printf(TEXT("Non-shrub category %s goes to Grass"), *Category),
          CategoryProfile.SubtypeFolder, FString(TEXT("Grass")));
    }

    // 预设分类 v3（2026-10-16 落地）：蕨类/草本/地被类的合成风预设由 Grass(branch1) 改为
    // Fern —— 判据来自 275 资产元数据扫描 + 71 资产 F1–F6 实跑（这些类别"跨簇叶尖对"中位
    // 1~11，结构归组才是对的；此前默认给 Grass，叶片与叶轴各成一个风单元会出现分离）。
    // 目录与面数档不变，仍然是 Vegetation/Grass 与 Grass 档预算。
    const TArray<FString> FernWindCategories = {
        TEXT("Fern"),      TEXT("Herb"),         TEXT("Garden Plant"),
        TEXT("Weed"),      TEXT("Ground Cover"), TEXT("Houseplant")};
    for (const FString &Category : FernWindCategories) {
      const FPlantAssetProfile FernWindProfile = ResolvePlantAssetProfile(
          {FString(TEXT("Megascans"))}, Category);
      TestTrue(
          FString::Printf(TEXT("Category %s uses Fern synthetic wind"), *Category),
          FernWindProfile.SyntheticWind == EPlantSyntheticWind::Fern);
      TestEqual(
          FString::Printf(TEXT("Category %s still lands under Grass"), *Category),
          FernWindProfile.SubtypeFolder, FString(TEXT("Grass")));
    }
    // 未做过实跑验证的类别保持原行为（Grass=branch1），不跟着一起改。
    const TArray<FString> KeepGrassWindCategories = {
        TEXT("Flowering Plant"), TEXT("Aquatic"), TEXT("Climber"),
        TEXT("Succulent"),       TEXT("Crop")};
    for (const FString &Category : KeepGrassWindCategories) {
      const FPlantAssetProfile KeepProfile = ResolvePlantAssetProfile(
          {FString(TEXT("Megascans"))}, Category);
      TestTrue(
          FString::Printf(TEXT("Category %s keeps grass branch1 wind"), *Category),
          KeepProfile.SyntheticWind == EPlantSyntheticWind::Branch1);
    }

    // 无库分类的植被（st9 等原生资产）只补目录，不套用 Megascans 的面数分档。
    const FPlantAssetProfile UnclassifiedProfile = ResolvePlantAssetProfile({});
    TestEqual(TEXT("Unclassified plant still lands under Grass"),
              UnclassifiedProfile.SubtypeFolder, FString(TEXT("Grass")));
    TestEqual(TEXT("Unclassified plant keeps no triangle budget"),
              UnclassifiedProfile.MaxLOD0Triangles, 0);
  }

  {
    // UV3 编码必须能被材质侧 HLSL 解码函数还原（10bit 位置 / 10bit 方向 / 8bit 权重）。
    const float PackedPosition =
        AssetHivePlantWind::PackPosition(FVector3f(0.4f, 0.7f, 1.0f));
    const float PackedDirection =
        AssetHivePlantWind::PackDirection(FVector3f(0.0f, 0.0f, 1.0f), true);
    const FVector2f Encoded = AssetHivePlantWind::EncodeUV3(
        AssetHivePlantWind::ToUV3Code(PackedPosition,
                                      AssetHivePlantWind::PositionMin,
                                      AssetHivePlantWind::PositionRange,
                                      AssetHivePlantWind::UV3CodeMax),
        AssetHivePlantWind::ToUV3Code(PackedDirection,
                                      AssetHivePlantWind::DirectionMin,
                                      AssetHivePlantWind::DirectionRange,
                                      AssetHivePlantWind::UV3CodeMax),
        AssetHivePlantWind::UV3WeightCodeMax, 0.5f);
    const int32 Low = AssetHivePlantWind::UV3Word(Encoded.X);
    const int32 High = AssetHivePlantWind::UV3Word(Encoded.Y);
    const float DecodedPosition =
        AssetHivePlantWind::PositionMin +
        (static_cast<float>(High / 16) / 1023.0f) * AssetHivePlantWind::PositionRange;
    const float DecodedDirection =
        AssetHivePlantWind::DirectionMin +
        (static_cast<float>((High % 16) * 64 + Low / 256) / 1023.0f) *
            AssetHivePlantWind::DirectionRange;
    const float DecodedWeight =
        AssetHivePlantWind::WeightMin +
        (static_cast<float>(Low % 256) / 255.0f) * AssetHivePlantWind::WeightRange;
    TestTrue(TEXT("UV3 round-trips packed position"),
             FMath::Abs(DecodedPosition - PackedPosition) < 0.002f);
    TestTrue(TEXT("UV3 round-trips packed direction"),
             FMath::Abs(DecodedDirection - PackedDirection) < 0.02f);
    TestTrue(TEXT("UV3 round-trips weight"), FMath::Abs(DecodedWeight - 1.0f) < 0.001f);
    bool bExact = true;
    for (int32 Word = 0; Word < 16384; ++Word) {
      const int32 R = Word & 255;
      const FVector2f UV = AssetHivePlantWind::EncodeUV3(Word / 16, (Word % 16) * 64, Word & 255, R / 255.f);
      bExact &= AssetHivePlantWind::UV3Word(UV.Y) == Word && (AssetHivePlantWind::UV3Word(UV.X) & 255) == (Word & 255)
             && AssetHivePlantWind::RippleNibble(UV.X, 1) + 16 * AssetHivePlantWind::RippleNibble(UV.Y, 0) == R;
    }
    TestTrue(TEXT("UV3 preserves every high word and every Ripple code"), bExact);
    TestTrue(TEXT("Packed direction decodes back to up vector"),
             FVector3f::DotProduct(AssetHivePlantWind::DecodeDirection(DecodedDirection),
                                   FVector3f(0.0f, 0.0f, 1.0f)) > 0.96f);
  }

  const FPlantAssetProfile UnknownProfile =
      ResolvePlantAssetProfile({FString(TEXT("Kit"))});
  TestEqual(TEXT("An unclassified plant uses the Grass folder"),
            UnknownProfile.SubtypeFolder, FString(TEXT("Grass")));
  TestFalse(TEXT("Unknown plant tag leaves collision untouched"),
            UnknownProfile.bHandleCollision);

  TestTrue(TEXT("Trunk slot token matches bark"),
           IsPlantTrunkSlotToken(TEXT("Common_Beech_Bark")));
  TestFalse(TEXT("Trunk slot token ignores atlas"),
            IsPlantTrunkSlotToken(TEXT("Common_Beech_Atlas")));
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FZionAssetHiveGrassParentMaterialTest,
    "AssetHive.Import.ZionGrassParentMaterial",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FZionAssetHiveGrassParentMaterialTest::RunTest(const FString &Parameters) {
  const FString GrassParent = TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_Grass_ST_VT.MI_Env_Grass_ST_VT");
  const auto Asset = MakeShared<FJsonObject>();
  Asset->SetArrayField(TEXT("standardAssetTags"),
                      {MakeShared<FJsonValueString>(TEXT(" Grass "))});
  Asset->SetArrayField(TEXT("zionTags"),
                      {MakeShared<FJsonValueString>(TEXT("Zion"))});
  Asset->SetBoolField(TEXT("hasExplicitZionTags"), true);
  TestEqual(TEXT("Zion grass chooses the exact requested parent without synthetic wind"),
            ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset), GrassParent);
  for (const TCHAR *Extension : {TEXT("fbx"), TEXT("st9")}) {
    Asset->SetArrayField(TEXT("modelFiles"),
                        {MakeShared<FJsonValueString>(FString::Printf(
                            TEXT("D:/Grass_GameWind/Grass_GameWind.%s"), Extension))});
    TestEqual(TEXT("Native model format does not change the tag rule"),
              ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset), GrassParent);
  }
  TestTrue(TEXT("3D Assets never use the plant override"),
           ResolveZionPlantParentMaterialPath(TEXT("3d"), Asset).IsEmpty());
  TestTrue(TEXT("Null asset never uses the plant override"),
           ResolveZionPlantParentMaterialPath(TEXT("3dplant"), nullptr).IsEmpty());
  Asset->SetBoolField(TEXT("hasExplicitZionTags"), false);
  TestEqual(TEXT("Grass is independent of Zion naming placeholders"),
            ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset), GrassParent);
  Asset->RemoveField(TEXT("hasExplicitZionTags"));
  TestEqual(TEXT("Legacy job keeps support for explicit Zion tags"),
            ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset), GrassParent);
  Asset->SetArrayField(TEXT("zionTags"),
                      {MakeShared<FJsonValueString>(TEXT(" ")),
                       MakeShared<FJsonValueNumber>(42)});
  TestEqual(TEXT("Grass is independent of malformed Zion tags"),
            ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset), GrassParent);
  Asset->RemoveField(TEXT("zionTags"));
  TestEqual(TEXT("Grass without any Zion tag uses ST"),
            ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset), GrassParent);
  Asset->SetArrayField(TEXT("zionTags"),
                      {MakeShared<FJsonValueString>(TEXT("Zion"))});
  Asset->SetStringField(TEXT("plantCategory"), TEXT("Grass"));
  Asset->SetArrayField(TEXT("tags"), {MakeShared<FJsonValueString>(TEXT("Grass"))});
  for (const TCHAR *Tag : {TEXT("Grassland")}) {
    Asset->SetArrayField(TEXT("standardAssetTags"),
                        {MakeShared<FJsonValueString>(Tag)});
    TestTrue(TEXT("Category, path and ordinary tags cannot replace standard Grass"),
             ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset).IsEmpty());
  }
  Asset->RemoveField(TEXT("standardAssetTags"));
  TestTrue(TEXT("Missing standard tags never fall back to category or ordinary tags"),
           ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset).IsEmpty());
  Asset->SetArrayField(TEXT("standardAssetTags"), {MakeShared<FJsonValueString>(TEXT("ThirdParty"))});
  Asset->SetStringField(TEXT("plantCategory"), TEXT("Ground Cover"));
  Asset->SetStringField(TEXT("plantSyntheticWind"), TEXT("none"));
  TestEqual(TEXT("Third party without wind uses the generic parent"),
            ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset),
            FString(TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_Foliage_ThirdParty_VT.MI_Env_Foliage_ThirdParty_VT")));
  Asset->SetStringField(TEXT("plantCategory"), TEXT("Shrub"));
  Asset->SetStringField(TEXT("plantSyntheticWind"), TEXT("bush"));
  TestEqual(TEXT("Legacy shrub resolves its original branch slot"),
            ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset, TEXT("Slot0"), TEXT("Rose_Branch_01")),
            FString(TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_Bush_Branch_ST_VT.MI_Env_Bush_Branch_ST_VT")));
  Asset->SetArrayField(TEXT("standardAssetTags"), {MakeShared<FJsonValueString>(TEXT("Grass")), MakeShared<FJsonValueString>(TEXT("ThirdParty"))});
  Asset->SetStringField(TEXT("plantSyntheticWind"), TEXT("herb"));
  TestEqual(TEXT("Herb preset uses Grass despite the legacy shrub category"),
            ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset), GrassParent);
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FZionAssetHiveNativeWindTest,
    "AssetHive.Import.ZionNativePlantWind",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FZionAssetHiveNativeWindTest::RunTest(const FString &Parameters) {
  const auto Profile = MakeShared<FJsonObject>();
  const auto Scalars = MakeShared<FJsonObject>();
  Scalars->SetNumberField(TEXT("SharedBend"), 35.82697677612305);
  Scalars->SetNumberField(TEXT("RippleFlexibility"), 0.0);
  Profile->SetObjectField(TEXT("scalarParameters"), Scalars);
  Profile->SetBoolField(TEXT("useRemappedUV3"), true);
  TestTrue(TEXT("Native wind accepts named numeric parameters including zero"),
           HasZionNativeWindParameters(Profile));
  bool bDeclared = false;
  TestTrue(TEXT("Declared remap enables UV3 when mesh data exists"),
           ResolveZionNativeUV3(Profile, nullptr, true, bDeclared));
  TestFalse(TEXT("Missing mesh UV3 disables a declared remap"),
            ResolveZionNativeUV3(Profile, nullptr, false, bDeclared));
  const auto Material = MakeShared<FJsonObject>();
  Material->SetStringField(TEXT("name"), TEXT("Bush_Branch"));
  const auto Switches = MakeShared<FJsonObject>();
  Switches->SetBoolField(TEXT("Use Remapped UV3"), false);
  Material->SetObjectField(TEXT("staticSwitchParameters"), Switches);
  Profile->SetArrayField(TEXT("materials"), {MakeShared<FJsonValueObject>(Material)});
  FStaticMaterial Slot;
  Slot.MaterialSlotName = FName(TEXT("Material_01"));
  Slot.ImportedMaterialSlotName = FName(TEXT("Bush_Branch"));
  TestTrue(TEXT("Material parameters match the preserved imported slot name"),
           FindZionNativeWindMaterial(Profile, Slot) == Material);
  TestFalse(TEXT("Per-material disabled UV3 wins over the common enable"),
            ResolveZionNativeUV3(Profile, Material, true, bDeclared));
  Profile->SetBoolField(TEXT("useRemappedUV3"), false);
  Switches->SetBoolField(TEXT("Use Remapped UV3"), true);
  TestFalse(TEXT("Explicitly absent remap never enables stale material switches"),
            ResolveZionNativeUV3(Profile, Material, true, bDeclared));

  UStaticMesh *Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
  Mesh->AddSourceModel();
  FMeshDescription *Description = Mesh->CreateMeshDescription(0);
  FStaticMeshAttributes Attributes(*Description);
  Attributes.Register();
  auto UVs = Attributes.GetVertexInstanceUVs();
  UVs.SetNumChannels(3);
  const FVertexInstanceID Vertex = Description->CreateVertexInstance(Description->CreateVertex());
  TestFalse(TEXT("Three UV channels cannot carry UV3"), HasZionNativeUV3(Mesh));
  UVs.SetNumChannels(4);
  TestFalse(TEXT("An allocated but empty UV3 is not native Branch2 data"), HasZionNativeUV3(Mesh));
  UVs.Set(Vertex, 3, FVector2f(0.25f, 0.75f));
  TestTrue(TEXT("Nonzero finite UV3 data is detected"), HasZionNativeUV3(Mesh));
  UVs.Set(Vertex, 3, FVector2f(1.0f / 16383.0f, 0.0f));
  TestTrue(TEXT("The smallest nonzero packed UV3 word remains valid data"), HasZionNativeUV3(Mesh));
  Mesh->AddSourceModel();
  FMeshDescription *SecondDescription = Mesh->CreateMeshDescription(1);
  FStaticMeshAttributes SecondAttributes(*SecondDescription);
  SecondAttributes.Register();
  SecondAttributes.GetVertexInstanceUVs().SetNumChannels(3);
  SecondDescription->CreateVertexInstance(SecondDescription->CreateVertex());
  TestFalse(TEXT("A source LOD without UV3 keeps the shared material remap disabled"), HasZionNativeUV3(Mesh));
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FZionAssetHiveBushParentMaterialTest,
    "AssetHive.Import.ZionBushParentMaterial",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FZionAssetHiveBushParentMaterialTest::RunTest(const FString &Parameters) {
  const FString BushParent = TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_Bush_ST_VT.MI_Env_Bush_ST_VT");
  const FString BranchParent = TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_Bush_Branch_ST_VT.MI_Env_Bush_Branch_ST_VT");
  const auto Asset = MakeShared<FJsonObject>();
  Asset->SetArrayField(TEXT("standardAssetTags"),
                      {MakeShared<FJsonValueString>(TEXT(" Bush "))});
  Asset->SetArrayField(TEXT("zionTags"),
                      {MakeShared<FJsonValueString>(TEXT("Zion"))});
  Asset->SetBoolField(TEXT("hasExplicitZionTags"), true);
  TestEqual(TEXT("Zion Bush uses the exact ST parent without synthetic wind"),
            ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset), BushParent);
  for (const TCHAR *Slot : {TEXT("Rose_Branch"), TEXT("Rose_branch_01"),
                            TEXT("Rose_Branch.001")}) {
    TestEqual(TEXT("Explicit Branch slot selects the Branch parent"),
              ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset, Slot),
              BranchParent);
    TestEqual(TEXT("Original imported slot name also identifies Branch"),
              ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset,
                                                 TEXT("Material_01"), Slot),
              BranchParent);
  }
  for (const TCHAR *Slot : {TEXT("Rose_Leaf"), TEXT("Branch"), TEXT("Rose_Bark"),
                            TEXT("Rose_Branches"), TEXT("Rose_Branching")}) {
    TestEqual(TEXT("Unmarked slots retain the default Bush parent"),
              ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset, Slot),
              BushParent);
  }
  TestTrue(TEXT("Non-plant assets cannot use the Bush parent"),
           ResolveZionPlantParentMaterialPath(TEXT("3d"), Asset,
                                              TEXT("Rose_Branch")).IsEmpty());
  Asset->SetBoolField(TEXT("hasExplicitZionTags"), false);
  TestEqual(TEXT("Bush is independent of the naming placeholder"),
            ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset), BushParent);
  Asset->SetBoolField(TEXT("hasExplicitZionTags"), true);
  Asset->RemoveField(TEXT("zionTags"));
  TestEqual(TEXT("Bush without a Zion tag uses ST"),
            ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset), BushParent);
  Asset->SetArrayField(TEXT("zionTags"),
                      {MakeShared<FJsonValueString>(TEXT("Zion"))});
  Asset->SetStringField(TEXT("plantCategory"), TEXT("Bush"));
  Asset->SetArrayField(TEXT("tags"), {MakeShared<FJsonValueString>(TEXT("Bush"))});
  Asset->SetArrayField(TEXT("standardAssetTags"),
                      {MakeShared<FJsonValueString>(TEXT("Tree"))});
  TestEqual(TEXT("Standard Tree uses its trunk/branch parent despite Bush category and ordinary tags"),
            ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset,
                                               TEXT("Rose_Branch")),
            FString(TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_Tree_ST_TrunkBranch_VT.MI_Env_Tree_ST_TrunkBranch_VT")));
  Asset->SetArrayField(TEXT("standardAssetTags"),
                      {MakeShared<FJsonValueString>(TEXT("Grass"))});
  TestEqual(TEXT("Grass keeps its own parent even with a Branch slot"),
            ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset,
                                               TEXT("Rose_Branch")),
            UAssetHiveSettings::GetDefaultPlantGrassSTParentMaterialPath());
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FZionAssetHiveTreeSlotParentTest,
    "AssetHive.Import.ZionTreeSlotParentMaterial",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FZionAssetHiveTreeSlotParentTest::RunTest(const FString &Parameters) {
  const FString Base = TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/");
  const auto Asset = MakeShared<FJsonObject>();
  Asset->SetArrayField(TEXT("zionTags"), {MakeShared<FJsonValueString>(TEXT("Zion"))});
  Asset->SetBoolField(TEXT("hasExplicitZionTags"), true);
  const auto ExpectedPath = [&Base](const FString &Name) {
    return Base + Name + TEXT(".") + Name;
  };
  for (const TCHAR *Tag : {TEXT("Tree"), TEXT("HeroFoliage")}) {
    Asset->SetArrayField(TEXT("standardAssetTags"), {MakeShared<FJsonValueString>(Tag)});
    for (const auto &Case : {
         TPair<FString, FString>(TEXT("Oak_TrunkBranch"), TEXT("MI_Env_Tree_ST_TrunkBranch_VT")),
         TPair<FString, FString>(TEXT("Oak_TrunkBranchTiling"), TEXT("MI_Env_Tree_ST_TrunkBranchTiling_VT")),
         TPair<FString, FString>(TEXT("Oak_Bark_Tiling"), TEXT("MI_Env_Tree_ST_TrunkBranchTiling_VT")),
         TPair<FString, FString>(TEXT("Oak_Bark"), TEXT("MI_Env_Tree_ST_TrunkBranch_VT")),
         TPair<FString, FString>(TEXT("Oak_TrunkBranchTilingPOM"), TEXT("MI_Env_Tree_ST_TrunkBranchTilingPOM_VT")),
         TPair<FString, FString>(TEXT("Oak_trunkbranchtilingpom.001"), TEXT("MI_Env_Tree_ST_TrunkBranchTilingPOM_VT")),
         TPair<FString, FString>(TEXT("Oak_TrunkBranchTiling_01"), TEXT("MI_Env_Tree_ST_TrunkBranchTiling_VT")),
         TPair<FString, FString>(TEXT("Oak_TB"), TEXT("MI_Env_Tree_ST_TrunkBranch_VT")),
         TPair<FString, FString>(TEXT("Oak_Trunk"), TEXT("MI_Env_Tree_ST_TrunkBranch_VT")),
         TPair<FString, FString>(TEXT("Oak_Branch"), TEXT("MI_Env_Tree_ST_TrunkBranch_VT")),
         TPair<FString, FString>(TEXT("tb"), TEXT("MI_Env_Tree_ST_TrunkBranch_VT")),
         TPair<FString, FString>(TEXT("Trunk"), TEXT("MI_Env_Tree_ST_TrunkBranch_VT")),
         TPair<FString, FString>(TEXT("branch"), TEXT("MI_Env_Tree_ST_TrunkBranch_VT")),
         TPair<FString, FString>(TEXT("Oak_TBTiling"), TEXT("MI_Env_Tree_ST_TrunkBranchTiling_VT")),
         TPair<FString, FString>(TEXT("Oak_TrunkTilling"), TEXT("MI_Env_Tree_ST_TrunkBranchTiling_VT")),
         TPair<FString, FString>(TEXT("Oak_BranchTiling"), TEXT("MI_Env_Tree_ST_TrunkBranchTiling_VT")),
         TPair<FString, FString>(TEXT("Oak_TrunkBranchTilling"), TEXT("MI_Env_Tree_ST_TrunkBranchTiling_VT")),
         TPair<FString, FString>(TEXT("Oak_TBTillingPOM"), TEXT("MI_Env_Tree_ST_TrunkBranchTilingPOM_VT")),
         TPair<FString, FString>(TEXT("Oak_TrunkTillingPOM_01"), TEXT("MI_Env_Tree_ST_TrunkBranchTilingPOM_VT")),
         TPair<FString, FString>(TEXT("Oak_BranchTilingPOM.001"), TEXT("MI_Env_Tree_ST_TrunkBranchTilingPOM_VT")),
         TPair<FString, FString>(TEXT("Oak_TrunkBranchTillingPOM"), TEXT("MI_Env_Tree_ST_TrunkBranchTilingPOM_VT")),
         TPair<FString, FString>(TEXT("Oak_Leaf"), TEXT("MI_Env_Tree_ST_VT")),
         TPair<FString, FString>(TEXT("Oak_TBLeaf"), TEXT("MI_Env_Tree_ST_VT")),
         TPair<FString, FString>(TEXT("Oak_TrunkTilling_Leaf"), TEXT("MI_Env_Tree_ST_TrunkBranchTiling_VT")),
         TPair<FString, FString>(TEXT("Oak_TrunkBranchTilingPOM_Leaf"), TEXT("MI_Env_Tree_ST_TrunkBranchTilingPOM_VT")),
         TPair<FString, FString>(TEXT("Oak_TrunkBranching"), TEXT("MI_Env_Tree_ST_VT"))}) {
      TestEqual(TEXT("Tree and HeroFoliage select the exact parent by terminal slot role"),
                ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset, Case.Key),
                ExpectedPath(Case.Value));
      TestEqual(TEXT("Imported slot names select the same exact parent"),
                ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset, TEXT("Material_01"), Case.Key),
                ExpectedPath(Case.Value));
    }
  }
  Asset->SetBoolField(TEXT("hasExplicitZionTags"), false);
  TestEqual(TEXT("Tree material selection does not require Zion tags"),
            ResolveZionPlantParentMaterialPath(TEXT("3dplant"), Asset), ExpectedPath(TEXT("MI_Env_Tree_ST_VT")));
  Asset->SetBoolField(TEXT("hasExplicitZionTags"), true);
  TestTrue(TEXT("Other asset types do not select Tree parents"),
           ResolveZionPlantParentMaterialPath(TEXT("3d"), Asset).IsEmpty());
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FZionAssetHiveWindSlotIdentityTest,
    "AssetHive.Import.ZionWindSlotIdentity",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FZionAssetHiveWindSlotIdentityTest::RunTest(const FString &Parameters) {
  const auto Profile = MakeShared<FJsonObject>();
  const auto Leaf = MakeShared<FJsonObject>();
  Leaf->SetStringField(TEXT("name"), TEXT("Oak_Leaf"));
  const auto Branch = MakeShared<FJsonObject>();
  Branch->SetStringField(TEXT("name"), TEXT("Oak_TrunkBranch"));
  Profile->SetArrayField(TEXT("materials"),
      {MakeShared<FJsonValueObject>(Branch), MakeShared<FJsonValueObject>(Leaf)});
  FStaticMaterial Slot;
  Slot.MaterialSlotName = FName(TEXT("Oak_TrunkBranch"));
  Slot.ImportedMaterialSlotName = FName(TEXT("Oak_Leaf"));
  int32 Index = INDEX_NONE;
  bool bAmbiguous = false;
  TestTrue(TEXT("Imported identity wins even when display name refers to a different entry"),
           FindZionNativeWindMaterial(Profile, Slot, &Index, &bAmbiguous) == Leaf);
  TestEqual(TEXT("Wind entry order need not match slot order"), Index, 1);
  Slot.ImportedMaterialSlotName = FName(TEXT("Missing"));
  TestFalse(TEXT("Missing original identity cannot fall back to another entry by display name"),
            FindZionNativeWindMaterial(Profile, Slot).IsValid());
  Slot.ImportedMaterialSlotName = NAME_None;
  TestTrue(TEXT("Display name is used when original identity is absent"),
           FindZionNativeWindMaterial(Profile, Slot) == Branch);
  Profile->SetArrayField(TEXT("materials"),
      {MakeShared<FJsonValueObject>(Branch), MakeShared<FJsonValueObject>(Branch)});
  TestFalse(TEXT("Duplicate exact entries are rejected instead of selecting the first"),
            FindZionNativeWindMaterial(Profile, Slot, &Index, &bAmbiguous).IsValid());
  TestTrue(TEXT("Duplicate matches report ambiguity"), bAmbiguous);
  Leaf->SetStringField(TEXT("name"), TEXT("Oak.Leaf"));
  Branch->SetStringField(TEXT("name"), TEXT("Oak_Leaf"));
  Profile->SetArrayField(TEXT("materials"),
      {MakeShared<FJsonValueObject>(Leaf), MakeShared<FJsonValueObject>(Branch)});
  Slot.MaterialSlotName = FName(TEXT("Oak_Leaf"));
  TestTrue(TEXT("Exact identity resolves names that collide after sanitization"),
           FindZionNativeWindMaterial(Profile, Slot, &Index) == Branch);
  TestEqual(TEXT("Different exact names retain different Wind entry identifiers"), Index, 1);
  Leaf->SetStringField(TEXT("name"), TEXT("Oak_TB"));
  Branch->SetStringField(TEXT("name"), TEXT("Oak_TrunkBranch"));
  Slot.MaterialSlotName = FName(TEXT("Oak_TB"));
  TestTrue(TEXT("Parent-role aliases do not merge distinct source Wind identities"),
           FindZionNativeWindMaterial(Profile, Slot, &Index) == Leaf);
  TestEqual(TEXT("TB keeps its own Wind record"), Index, 0);
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FZionAssetHivePlantMaterialNameTest,
    "AssetHive.Import.ZionPlantMaterialName",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FZionAssetHivePlantMaterialNameTest::RunTest(const FString &Parameters) {
  for (const TCHAR *Tag : {TEXT("Grass"), TEXT("Bush"), TEXT("Tree"), TEXT("HeroFoliage")}) {
    TMap<FString, FString> Names;
    TSet<FName> UsedNames;
    const FString Stem = FString::Printf(TEXT("Env_%s_Conifer_01"), Tag);
    const FString Leaf = ReserveZionPlantMaterialName(Stem, TEXT("leaf:uv3"), Names, UsedNames);
    TestEqual(TEXT("单实例不含风动或 UV 技术后缀"), Leaf, Stem);
    TestEqual(TEXT("相同身份跨网格复用名称"),
        ReserveZionPlantMaterialName(Stem, TEXT("leaf:uv3"), Names, UsedNames), Leaf);
    const FString OtherWind = ReserveZionPlantMaterialName(
        Stem, TEXT("other:uv3"), Names, UsedNames);
    TestEqual(TEXT("不同风条目仅用普通序号区分"), OtherWind, Stem + TEXT("_02"));
    TestEqual(TEXT("UV3 不同仍保持独立且不写入名称"),
        ReserveZionPlantMaterialName(Stem, TEXT("leaf:no_uv3"), Names, UsedNames),
        Stem + TEXT("_03"));
    TestEqual(TEXT("保留树干角色后缀"),
        ReserveZionPlantMaterialName(Stem + TEXT("_TrunkBranch"),
                                    TEXT("trunk:uv3"), Names, UsedNames),
        Stem + TEXT("_TrunkBranch"));
    TestEqual(TEXT("UE 大小写相同的名字也避免覆盖"),
        ReserveZionPlantMaterialName(Stem.ToLower(), TEXT("unmatched"), Names, UsedNames),
        Stem.ToLower() + TEXT("_04"));
    TestFalse(TEXT("没有 Wind 后缀"), OtherWind.Contains(TEXT("_Wind")));
    TestFalse(TEXT("没有 UV3 后缀"), OtherWind.Contains(TEXT("_UV3")));
  }
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveSourceCollisionTest,
    "AssetHive.Import.SourceCollision",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveSourceCollisionTest::RunTest(const FString &Parameters) {
  UStaticMesh *Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
  FGCObjectScopeGuard Guard(Mesh);
  Mesh->AddSourceModel();
  Mesh->GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2, 1, 1);
  GetMutableNaniteSettings(Mesh)->bEnabled = true;
  GetMutableNaniteSettings(Mesh)->KeepPercentTriangles = 0.01f;

  // 不构建渲染数据，验证凸包输入完全来自源网格。远处三角形禁用碰撞。
  FMeshDescription Source;
  FStaticMeshAttributes Attributes(Source);
  Attributes.Register();
  auto Positions = Attributes.GetVertexPositions();
  const FVertexID Unused = Source.CreateVertex();
  const FPolygonGroupID Box = Source.CreatePolygonGroup();
  const FPolygonGroupID Excluded = Source.CreatePolygonGroup();
  auto AddVertex = [&](float X, float Y, float Z) {
    const FVertexID ID = Source.CreateVertex();
    Positions[ID] = FVector3f(X, Y, Z);
    return Source.CreateVertexInstance(ID);
  };
  FVertexInstanceID V[8];
  for (int32 I = 0; I < 8; ++I) {
    V[I] = AddVertex((I & 1) ? 10.f : 0.f, (I & 2) ? 10.f : 0.f, (I & 4) ? 10.f : 0.f);
  }
  const int32 Faces[][3] = {
      {0, 2, 3}, {0, 3, 1}, {4, 5, 7}, {4, 7, 6},
      {0, 1, 5}, {0, 5, 4}, {2, 6, 7}, {2, 7, 3},
      {0, 4, 6}, {0, 6, 2}, {1, 3, 7}, {1, 7, 5}};
  for (const auto &Face : Faces) {
    Source.CreateTriangle(Box, {V[Face[0]], V[Face[1]], V[Face[2]]});
  }
  Source.CreateTriangle(Excluded, {V[1], V[3], AddVertex(500.f, 0.f, 0.f)});
  Source.DeleteVertex(Unused);
  FMeshSectionInfo Info(1);
  Info.bEnableCollision = false;
  Mesh->GetSectionInfoMap().Set(0, 1, Info);
  TArray<FVector3f> Vertices;
  TArray<uint32> Indices;
  Collect3DAssetCollisionGeometry(Source, Mesh->GetSectionInfoMap(),
                                  FVector3f(2, 1, 1), Vertices, Indices);
  TestEqual(TEXT("仅使用启用碰撞的八个点"), Vertices.Num(), 8);
  TestEqual(TEXT("原始十二个三角形"), Indices.Num(), 36);
  TestTrue(TEXT("构建缩放只应用一次"), Vertices.Contains(FVector3f(20, 10, 10)));
  TestFalse(TEXT("稀疏顶点重映射有效"),
            Indices.ContainsByPredicate([&](uint32 I) { return I >= uint32(Vertices.Num()); }));

  const FMeshDescription *LOD0 = Mesh->CreateMeshDescription(0, MoveTemp(Source));
  TestTrue(TEXT("未设置独立高精度源时使用原始 LOD0"),
           Get3DAssetCollisionSource(*Mesh) == LOD0);
  if (!TestTrue(TEXT("源网格生成凸包"), Generate3DAssetSourceCollision(*Mesh))) {
    return false;
  }
  const auto &Hulls = Mesh->GetBodySetup()->AggGeom.ConvexElems;
  TestTrue(TEXT("UE 默认最多四个凸包"), Hulls.Num() > 0 && Hulls.Num() <= 4);
  for (const FKConvexElem &Hull : Hulls) {
    TestTrue(TEXT("默认每个凸包最多十六个顶点"), Hull.VertexData.Num() <= 16);
  }
  const FMeshDescription *HiRes = Mesh->CreateHiResMeshDescription(*LOD0);
  TestTrue(TEXT("优先使用有效 Nanite 高精度源"), Get3DAssetCollisionSource(*Mesh) == HiRes);

  // 已经存在的简单碰撞应原样保留，不能再次分解并覆盖自定义凸包。
  const FName CustomHullName(TEXT("UCX_AssetHive_SourceCollision_00"));
  Mesh->GetBodySetup()->AggGeom.ConvexElems[0].SetName(CustomHullName);
  Configure3DAssetCollision(Mesh);
  const auto &Preserved = Mesh->GetBodySetup()->AggGeom.ConvexElems;
  TestTrue(TEXT("保留已有自定义凸包"),
           !Preserved.IsEmpty() && Preserved[0].GetName() == CustomHullName);
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveMeshTriangleBudgetTest,
    "AssetHive.Import.MeshTriangleBudget",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveMeshTriangleBudgetTest::RunTest(const FString &Parameters) {
  // A flat quad grid gives a deterministic triangle count to budget against.
  const int32 Grid = 40; // 2 * 40 * 40 = 3200 source triangles
  const int32 SourceTriangles = Grid * Grid * 2;
  const int32 SmallBudget = 320;
  const int32 LargeBudget = SourceTriangles;

  auto MakeGridMesh = [Grid](float Step, const TCHAR *Name) {
    UStaticMesh *Mesh =
        NewObject<UStaticMesh>(GetTransientPackage(), FName(Name), RF_Transient);
    Mesh->AddSourceModel();

    FMeshDescription Description;
    FStaticMeshAttributes Attributes(Description);
    Attributes.Register();
    TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
    TVertexInstanceAttributesRef<FVector2f> UVs =
        Attributes.GetVertexInstanceUVs();
    TVertexInstanceAttributesRef<FVector3f> Normals =
        Attributes.GetVertexInstanceNormals();
    const FPolygonGroupID Group = Description.CreatePolygonGroup();
    Attributes.GetPolygonGroupMaterialSlotNames()[Group] =
        FName(TEXT("Material_0"));

    TArray<TArray<FVertexInstanceID>> Instances;
    Instances.SetNum((Grid + 1) * (Grid + 1));
    for (int32 Y = 0; Y <= Grid; ++Y) {
      for (int32 X = 0; X <= Grid; ++X) {
        const FVertexID Vertex = Description.CreateVertex();
        Positions[Vertex] = FVector3f(X * Step, Y * Step, X * Step);
        TArray<FVertexInstanceID> &Corners = Instances[Y * (Grid + 1) + X];
        for (int32 Corner = 0; Corner < 2; ++Corner) {
          const FVertexInstanceID Instance =
              Description.CreateVertexInstance(Vertex);
          UVs.Set(Instance, 0,
                  FVector2f(X / static_cast<float>(Grid),
                            Y / static_cast<float>(Grid)));
          Normals[Instance] = FVector3f(0.0f, 0.0f, 1.0f);
          Corners.Add(Instance);
        }
      }
    }
    auto Corner = [&Instances, Grid](int32 X, int32 Y, int32 Slot) {
      return Instances[Y * (Grid + 1) + X][Slot];
    };
    for (int32 Y = 0; Y < Grid; ++Y) {
      for (int32 X = 0; X < Grid; ++X) {
        Description.CreateTriangle(
            Group,
            {Corner(X, Y, 0), Corner(X + 1, Y, 0), Corner(X + 1, Y + 1, 0)});
        Description.CreateTriangle(
            Group,
            {Corner(X, Y, 1), Corner(X + 1, Y + 1, 1), Corner(X, Y + 1, 1)});
      }
    }
    Mesh->CreateMeshDescription(0, MoveTemp(Description));
    Mesh->CommitMeshDescription(0);
    return Mesh;
  };

  UAssetHiveSettings *Settings = GetMutableDefault<UAssetHiveSettings>();
  const int32 SavedMaxTriangles = Settings->Asset3DMaxLOD0Triangles;
  const int32 SavedLargeTriangles = Settings->Asset3DLargeMaxLOD0Triangles;
  const float SavedThreshold = Settings->Asset3DLargeSizeThresholdCm;
  const int32 SavedPropsTriangles = Settings->Asset3DPropsMaxLOD0Triangles;
  const int32 SavedKitsTriangles = Settings->Asset3DKitsMaxLOD0Triangles;
  const int32 SavedMegaTriangles = Settings->Asset3DMegaMaxLOD0Triangles;
  const int32 SavedDestructibleTriangles = Settings->Asset3DDestructibleMaxLOD0Triangles;

  // 4 m asset, well inside the default 300k spec: Nanite stays untouched.
  UStaticMesh *SmallMesh = MakeGridMesh(10.0f, TEXT("AssetHiveSmallProbe"));
  FGCObjectScopeGuard SmallMeshGuard(SmallMesh);
  TestEqual(TEXT("Fixture triangle count"),
            SmallMesh->GetMeshDescription(0)->Triangles().Num(), SourceTriangles);
  FString SmallSummary;
  TestFalse(TEXT("In-budget asset keeps 100% of the source"),
            ApplyNaniteTriangleBudget(SmallMesh, SmallSummary));
  TestTrue(TEXT("Keep percentage stays at 1.0"),
           FMath::IsNearlyEqual(GetMutableNaniteSettings(SmallMesh)->KeepPercentTriangles,
                                1.0f));

  // Tightening the spec makes the same asset shrink through Nanite.
  Settings->Asset3DMaxLOD0Triangles = SmallBudget;
  SmallSummary.Reset();
  TestTrue(TEXT("Oversized asset receives a Nanite keep percentage"),
           ApplyNaniteTriangleBudget(SmallMesh, SmallSummary));
  TestTrue(TEXT("Keep percentage follows the triangle spec"),
           FMath::IsNearlyEqual(GetMutableNaniteSettings(SmallMesh)->KeepPercentTriangles,
                                static_cast<float>(SmallBudget) /
                                    static_cast<float>(SourceTriangles),
                                0.001f));
  TestTrue(TEXT("Summary reports the budget"),
           SmallSummary.Contains(TEXT("keep")));

  // A 40 m asset is routed to the large asset budget instead.
  UStaticMesh *LargeMesh = MakeGridMesh(100.0f, TEXT("AssetHiveLargeProbe"));
  FGCObjectScopeGuard LargeMeshGuard(LargeMesh);
  Settings->Asset3DMaxLOD0Triangles = 100;
  Settings->Asset3DLargeMaxLOD0Triangles = LargeBudget;
  FString LargeSummary;
  TestFalse(TEXT("Large asset ignores the small asset budget"),
            ApplyNaniteTriangleBudget(LargeMesh, LargeSummary));
  TestTrue(TEXT("Large asset keeps 100% of the source"),
           FMath::IsNearlyEqual(GetMutableNaniteSettings(LargeMesh)->KeepPercentTriangles,
                                1.0f));
  TestTrue(TEXT("Summary stays empty when nothing changes"),
           LargeSummary.IsEmpty());

  // The large asset still shrinks when its own budget is exceeded.
  Settings->Asset3DLargeMaxLOD0Triangles = SmallBudget;
  TestTrue(TEXT("Large asset uses its own budget"),
           ApplyNaniteTriangleBudget(LargeMesh, LargeSummary));
  TestTrue(TEXT("Large asset keep percentage follows the large spec"),
           FMath::IsNearlyEqual(GetMutableNaniteSettings(LargeMesh)->KeepPercentTriangles,
                                static_cast<float>(SmallBudget) /
                                    static_cast<float>(SourceTriangles),
                                0.001f));

  // Props 固定预算（2026-10-28）：与尺寸无关，直接使用 override。
  UStaticMesh *PropsMesh = MakeGridMesh(10.0f, TEXT("AssetHivePropsProbe"));
  FGCObjectScopeGuard PropsMeshGuard(PropsMesh);
  Settings->Asset3DPropsMaxLOD0Triangles = SmallBudget;
  FString PropsSummary;
  TestTrue(TEXT("Props fixed budget overrides the size-based spec"),
           ApplyNaniteTriangleBudget(PropsMesh, PropsSummary, SmallBudget));
  TestTrue(TEXT("Props keep percentage follows the fixed budget"),
           FMath::IsNearlyEqual(GetMutableNaniteSettings(PropsMesh)->KeepPercentTriangles,
                                static_cast<float>(SmallBudget) /
                                    static_cast<float>(SourceTriangles),
                                0.001f));

  // Kits / MEGA 固定预算（2026-10-28）：10 万面，与尺寸无关。
  UStaticMesh *KitsMesh = MakeGridMesh(10.0f, TEXT("AssetHiveKitsProbe"));
  FGCObjectScopeGuard KitsMeshGuard(KitsMesh);
  Settings->Asset3DKitsMaxLOD0Triangles = SmallBudget;
  FString KitsSummary;
  TestTrue(TEXT("Kits fixed budget overrides the size-based spec"),
           ApplyNaniteTriangleBudget(
               KitsMesh, KitsSummary,
               UAssetHiveSettings::GetAsset3DKitsMaxLOD0Triangles()));
  TestTrue(TEXT("Kits keep percentage follows the fixed budget"),
           FMath::IsNearlyEqual(GetMutableNaniteSettings(KitsMesh)->KeepPercentTriangles,
                                static_cast<float>(SmallBudget) /
                                    static_cast<float>(SourceTriangles),
                                0.001f));
  UStaticMesh *MegaMesh = MakeGridMesh(10.0f, TEXT("AssetHiveMegaProbe"));
  FGCObjectScopeGuard MegaMeshGuard(MegaMesh);
  Settings->Asset3DMegaMaxLOD0Triangles = SmallBudget;
  FString MegaSummary;
  TestTrue(TEXT("MEGA fixed budget overrides the size-based spec"),
           ApplyNaniteTriangleBudget(
               MegaMesh, MegaSummary,
               UAssetHiveSettings::GetAsset3DMegaMaxLOD0Triangles()));
  TestTrue(TEXT("MEGA keep percentage follows the fixed budget"),
           FMath::IsNearlyEqual(GetMutableNaniteSettings(MegaMesh)->KeepPercentTriangles,
                                static_cast<float>(SmallBudget) /
                                    static_cast<float>(SourceTriangles),
                                0.001f));

  // Destructible 固定预算（2026-10-28）：10 万面，与尺寸无关。
  UStaticMesh *DestructibleMesh =
      MakeGridMesh(10.0f, TEXT("AssetHiveDestructibleProbe"));
  FGCObjectScopeGuard DestructibleMeshGuard(DestructibleMesh);
  Settings->Asset3DDestructibleMaxLOD0Triangles = SmallBudget;
  FString DestructibleSummary;
  TestTrue(TEXT("Destructible fixed budget overrides the size-based spec"),
           ApplyNaniteTriangleBudget(
               DestructibleMesh, DestructibleSummary,
               UAssetHiveSettings::GetAsset3DDestructibleMaxLOD0Triangles()));
  TestTrue(TEXT("Destructible keep percentage follows the fixed budget"),
           FMath::IsNearlyEqual(GetMutableNaniteSettings(DestructibleMesh)->KeepPercentTriangles,
                                static_cast<float>(SmallBudget) /
                                    static_cast<float>(SourceTriangles),
                                0.001f));

  // Dressing 绝对兜底（2026-10-29）：第二轮上限检查，只降不升。
  Settings->Asset3DMaxLOD0Triangles = SmallBudget;
  UStaticMesh *ClampMesh = MakeGridMesh(10.0f, TEXT("AssetHiveClampProbe"));
  FGCObjectScopeGuard ClampMeshGuard(ClampMesh);
  GetMutableNaniteSettings(ClampMesh)->KeepPercentTriangles = 1.0f;
  FString ClampSummary;
  TestTrue(TEXT("Dressing 兜底会把超预算网格压到上限"),
           ClampNaniteDressingBudget(ClampMesh, ClampSummary));
  TestTrue(TEXT("Dressing 兜底后的 keep 等于上限 / 源面数"),
           FMath::IsNearlyEqual(
               GetMutableNaniteSettings(ClampMesh)->KeepPercentTriangles,
               static_cast<float>(SmallBudget) /
                   static_cast<float>(SourceTriangles),
               0.001f));
  GetMutableNaniteSettings(ClampMesh)->KeepPercentTriangles = 0.01f;
  FString ClampAgainSummary;
  TestFalse(TEXT("Dressing 兜底不会抬高更严档位的 keep"),
            ClampNaniteDressingBudget(ClampMesh, ClampAgainSummary));
  TestTrue(TEXT("更严档位（如 Props 15 万）的 keep 保持不变"),
           FMath::IsNearlyEqual(
               GetMutableNaniteSettings(ClampMesh)->KeepPercentTriangles, 0.01f));

  // 5 m 分档边界（2026-10-28）：≥ 阈值用大件预算，略低于阈值用常规预算。
  const double Limit = UAssetHiveSettings::GetAsset3DLargeSizeThresholdCm();
  TestEqual(TEXT("Exact threshold stays standard"), ResolveScanSourceTriangleBudget(FVector(Limit)),
            UAssetHiveSettings::GetAsset3DMaxLOD0Triangles());
  TestEqual(TEXT("A long wall is not large in all dimensions"), ResolveScanSourceTriangleBudget(FVector(900, 10, 900)),
            UAssetHiveSettings::GetAsset3DMaxLOD0Triangles());
  TestEqual(TEXT("All axes exceed the threshold"), ResolveScanSourceTriangleBudget(FVector(Limit + 1)),
            UAssetHiveSettings::GetAsset3DLargeMaxLOD0Triangles());

  Settings->Asset3DMaxLOD0Triangles = SavedMaxTriangles;
  Settings->Asset3DLargeMaxLOD0Triangles = SavedLargeTriangles;
  Settings->Asset3DLargeSizeThresholdCm = SavedThreshold;
  Settings->Asset3DPropsMaxLOD0Triangles = SavedPropsTriangles;
  Settings->Asset3DKitsMaxLOD0Triangles = SavedKitsTriangles;
  Settings->Asset3DMegaMaxLOD0Triangles = SavedMegaTriangles;
  Settings->Asset3DDestructibleMaxLOD0Triangles = SavedDestructibleTriangles;
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHivePlantOpaqueBudgetTest,
    "AssetHive.Plants.OpaqueTriangleBudget",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHivePlantOpaqueBudgetTest::RunTest(const FString &Parameters) {
  const FPlantAssetProfile GrassProfile =
      ResolvePlantAssetProfile({FString(TEXT("Grass"))});
  TestEqual(TEXT("Grass static mesh"), ResolveOpaquePlantTriangleBudget(GrassProfile, 150000), 10000);
  TestEqual(TEXT("Smaller requested limit"), ResolveOpaquePlantTriangleBudget(GrassProfile, 6000), 6000);
  TestEqual(TEXT("Bush static mesh"), ResolveOpaquePlantTriangleBudget(ResolvePlantAssetProfile({FString(TEXT("Bush"))}), 300000), 35000);
  TestEqual(TEXT("Shrub category uses Bush"), ResolveOpaquePlantTriangleBudget(ResolvePlantAssetProfile({FString(TEXT("Megascans"))}, TEXT("Shrub"))), 35000);
  TestEqual(TEXT("Scanned grass"), ResolveOpaquePlantTriangleBudget(ResolvePlantAssetProfile({FString(TEXT("Megascans"))}, TEXT("Fern"))), 20000);
  TestEqual(TEXT("Tree static mesh"), ResolveOpaquePlantTriangleBudget(ResolvePlantAssetProfile({FString(TEXT("Tree"))})), 100000);

  // 未分类植被（无库分类的 st9）：两边都不分档，保持不干预面数。
  const FPlantAssetProfile UnclassifiedProfile = ResolvePlantAssetProfile({});
  TestEqual(TEXT("Unclassified plants stay unbudgeted"),
            ResolveOpaquePlantTriangleBudget(UnclassifiedProfile), 0);
  return true;
}

// 合成风位置焊接（2026-10-07）：不透明裁切产出的 FBX 会把同一位置的顶点逐角拆开，
// 只按共享顶点判定连通片会把每个三角形当成独立片，各片锚点/方向/权重不同 -> WPO 顶点撕裂。
// 这里用两个共享一条边（位置重合、顶点独立）的三角形验证焊接后归为同一连通片。
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHivePlantWindWeldTest,
                                 "AssetHive.Plants.SyntheticWindWelding",
                                 EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHivePlantWindWeldTest::RunTest(const FString &Parameters) {
  const TArray<FVector3f> Positions = {
      FVector3f(0.0f, 0.0f, 0.0f), FVector3f(10.0f, 0.0f, 0.0f),
      FVector3f(0.0f, 10.0f, 0.0f),  // 第一个三角形 0-1-2
      FVector3f(10.0f, 0.0f, 0.0f), FVector3f(0.0f, 10.0f, 0.0f),
      FVector3f(10.0f, 10.0f, 0.0f)};  // 第二个三角形 3-4-5（3/4 与 1/2 位置重合）
  TArray<int32> Parents;
  Parents.SetNumUninitialized(Positions.Num());
  for (int32 Index = 0; Index < Parents.Num(); ++Index) {
    Parents[Index] = Index;
  }
  auto FindRoot = [&Parents](int32 Index) {
    while (Parents[Index] != Index) {
      Parents[Index] = Parents[Parents[Index]];
      Index = Parents[Index];
    }
    return Index;
  };
  auto Union = [&Parents, &FindRoot](int32 A, int32 B) {
    const int32 RootA = FindRoot(A);
    const int32 RootB = FindRoot(B);
    if (RootA != RootB) {
      Parents[RootB] = RootA;
    }
  };
  Union(0, 1);
  Union(0, 2);
  Union(3, 4);
  Union(3, 5);
  TestNotEqual(TEXT("逐角拆分的两个三角形焊接前是两片"), FindRoot(0), FindRoot(3));
  const int32 Merged = AssetHivePlantWind::WeldCoincidentVertices(
      Positions.Num(),
      [&Positions](int32 VertexIndex) { return Positions[VertexIndex]; }, Parents,
      0.01f);
  TestEqual(TEXT("焊接合并的重复顶点数量"), Merged, 2);
  TestEqual(TEXT("共享位置的三角形合并为同一片"), FindRoot(0), FindRoot(3));
  TestEqual(TEXT("重合位置的顶点同片"), FindRoot(1), FindRoot(4));
  TestEqual(TEXT("另一重合位置的顶点同片"), FindRoot(2), FindRoot(5));
  TestTrue(TEXT("焊接不改动顶点位置数量"), Positions.Num() == 6);
  return true;
}

// 合成风卡片参考（2026-10-07）：不透明裁切网格的碎片只有毫米级，若按碎片自身归一化权重，
// 碎片内权重会瞬间走完 0..1（视觉上被拉成长条）。这里用一张 0..10cm 的卡片 + 位于卡片顶端
// 的一小块裁切碎片验证：碎片顶点改用卡片尺度权重后，片内权重跨度应接近 0。
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHivePlantWindCardReferenceTest,
                                 "AssetHive.Plants.SyntheticWindCardReference",
                                 EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHivePlantWindCardReferenceTest::RunTest(const FString &Parameters) {
  UStaticMesh *ReferenceMesh = NewObject<UStaticMesh>(
      GetTransientPackage(), FName(TEXT("AssetHiveWindCardProbe")), RF_Transient);
  FGCObjectScopeGuard ReferenceGuard(ReferenceMesh);
  ReferenceMesh->AddSourceModel();
  {
    FMeshDescription Description;
    FStaticMeshAttributes Attributes(Description);
    Attributes.Register();
    TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
    TVertexInstanceAttributesRef<FVector2f> UVs =
        Attributes.GetVertexInstanceUVs();
    UVs.SetNumChannels(1);
    const FPolygonGroupID Group = Description.CreatePolygonGroup();
    Attributes.GetPolygonGroupMaterialSlotNames()[Group] =
        FName(TEXT("Material_0"));
    const FVertexID V0 = Description.CreateVertex();
    const FVertexID V1 = Description.CreateVertex();
    const FVertexID V2 = Description.CreateVertex();
    const FVertexID V3 = Description.CreateVertex();
    Positions[V0] = FVector3f(0.0f, 0.0f, 0.0f);
    Positions[V1] = FVector3f(10.0f, 0.0f, 0.0f);
    Positions[V2] = FVector3f(10.0f, 0.0f, 10.0f);
    Positions[V3] = FVector3f(0.0f, 0.0f, 10.0f);
    const FVertexInstanceID I0 = Description.CreateVertexInstance(V0);
    const FVertexInstanceID I1 = Description.CreateVertexInstance(V1);
    const FVertexInstanceID I2 = Description.CreateVertexInstance(V2);
    const FVertexInstanceID I3 = Description.CreateVertexInstance(V3);
    // UV0 = 卡片在 atlas 里的区域（0..0.1）：裁切碎片靠 UV0 反查所属卡片。
    UVs.Set(I0, 0, FVector2f(0.0f, 0.0f));
    UVs.Set(I1, 0, FVector2f(0.1f, 0.0f));
    UVs.Set(I2, 0, FVector2f(0.1f, 0.1f));
    UVs.Set(I3, 0, FVector2f(0.0f, 0.1f));
    Description.CreateTriangle(Group, {I0, I1, I2});
    Description.CreateTriangle(Group, {I0, I2, I3});
    ReferenceMesh->CreateMeshDescription(0, MoveTemp(Description));
    ReferenceMesh->CommitMeshDescription(0);
  }

  FPlantWindCardReference CardReference;
  TestTrue(TEXT("从原始网格推导出卡片参考"),
           BuildPlantWindCardReference(ReferenceMesh,
                                       EPlantWindFrondMergeMode::None,
                                       CardReference));
  TestEqual(TEXT("卡片数量"), CardReference.Cards.Num(), 1);
  if (CardReference.Cards.Num() == 1) {
    TestTrue(TEXT("卡片方向为 +Z"), CardReference.Cards[0].Direction.Z > 0.99f);
    TestTrue(TEXT("卡片最大投影接近卡片高度"),
             FMath::IsNearlyEqual(CardReference.Cards[0].MaxProjection, 10.0f,
                                  0.6f));
  }
  TestEqual(TEXT("UV0 写入卡片参考"), CardReference.Surface.TriangleUVs.Num(), 6);
  float UVLookupDistance = 0.0f;
  TestEqual(TEXT("UV0 反查命中卡片"),
            CardReference.Surface.FindCardByUV(FVector2f(0.05f, 0.05f),
                                               FVector3f(5.0f, 0.0f, 5.0f),
                                               UVLookupDistance),
            0);
  TestEqual(TEXT("UV0 落在卡片之外时不命中"),
            CardReference.Surface.FindCardByUV(FVector2f(0.5f, 0.5f),
                                               FVector3f(5.0f, 0.0f, 5.0f),
                                               UVLookupDistance),
            INDEX_NONE);
  // Two coplanar cards use the same atlas region but different UV parameterizations.
  // A nearest-3D vote cannot distinguish them; the barycentric UV witness can.
  AssetHivePlantWind::FPlantWindCardSurface Overlap;
  Overlap.Positions = {FVector3f(0,0,0),FVector3f(10,0,0),FVector3f(0,10,0)};
  Overlap.TriangleIndices = {0,1,2,0,1,2};
  Overlap.CardOfTriangle = {0,1};
  Overlap.TriangleUVs = {FVector2f(0,0),FVector2f(1,0),FVector2f(0,1),
                         FVector2f(1,0),FVector2f(0,0),FVector2f(0,1)};
  Overlap.BuildGrid();
  const auto SourceHit = Overlap.ProjectCutPoint(FVector3f(2,3,0),FVector2f(.5f,.3f),0);
  TestEqual(TEXT("Cut corner follows its original leaf even if the fragment voted for its neighbour"),SourceHit.Triangle,1);
  TestTrue(TEXT("Cut corner preserves original face weights"),SourceHit.Barycentric.Equals(FVector3f(.5f,.2f,.3f),1.e-5f));
  TestEqual(TEXT("A neighbouring face cannot steal a corner from the assigned card"),
            Overlap.ProjectCutPoint(FVector3f(2,3,0),FVector2f(.5f,.3f),0,0).Triangle,INDEX_NONE);
  const FVector3f CutP[3] = {FVector3f(2,3,0),FVector3f(6,2,0),FVector3f(3,3,0)};
  const FVector2f CutUV[3] = {FVector2f(.5f,.3f),FVector2f(.2f,.2f),FVector2f(.4f,.3f)};
  AssetHivePlantWind::FPlantWindCardSurface::FSourcePoint CutHits[3];
  TestEqual(TEXT("The centroid lies on two overlapping cards and alone prefers card zero"),
            Overlap.ProjectCutPoint((CutP[0]+CutP[1]+CutP[2])/3.f,(CutUV[0]+CutUV[1]+CutUV[2])/3.f,0).Card,0);
  TestEqual(TEXT("All three corners identify card one notwithstanding the centroid tie"),
            Overlap.ResolveCutFace(CutP,CutUV,0,CutHits),1);
  const auto SharedEdge = Overlap.ProjectCutPoint(FVector3f(5,0,0),FVector2f(.5f,0),1);
  TestEqual(TEXT("Coincident edge uses the parent of the face interior"),SharedEdge.Triangle,1);
  TestEqual(TEXT("Geometry outside the source projection radius has no face witness"),
            Overlap.ProjectCutPoint(FVector3f(2,3,2),FVector2f(.5f,.3f),1).Triangle,INDEX_NONE);
  // 裁切碎片：卡片顶端的一小块（0..0.2cm 宽、9.8..10cm 高）。
  UStaticMesh *CutMesh = NewObject<UStaticMesh>(
      GetTransientPackage(), FName(TEXT("AssetHiveWindCutProbe")), RF_Transient);
  FGCObjectScopeGuard CutGuard(CutMesh);
  CutMesh->AddSourceModel();
  {
    FMeshDescription Description;
    FStaticMeshAttributes Attributes(Description);
    Attributes.Register();
    TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
    const FPolygonGroupID Group = Description.CreatePolygonGroup();
    Attributes.GetPolygonGroupMaterialSlotNames()[Group] =
        FName(TEXT("Material_0"));
    TVertexInstanceAttributesRef<FVector2f> UVs =
        Attributes.GetVertexInstanceUVs();
    UVs.SetNumChannels(1);
    const FVertexID V0 = Description.CreateVertex();
    const FVertexID V1 = Description.CreateVertex();
    const FVertexID V2 = Description.CreateVertex();
    Positions[V0] = FVector3f(0.0f, 0.0f, 9.8f);
    Positions[V1] = FVector3f(0.2f, 0.0f, 9.8f);
    Positions[V2] = FVector3f(0.0f, 0.0f, 10.0f);
    const FVertexInstanceID I0 = Description.CreateVertexInstance(V0);
    const FVertexInstanceID I1 = Description.CreateVertexInstance(V1);
    const FVertexInstanceID I2 = Description.CreateVertexInstance(V2);
    // 碎片位于卡片顶端：UV0 与 3D 位置一致（卡片 10cm ↔ UV 0..0.1）。
    UVs.Set(I0, 0, FVector2f(0.000f, 0.098f));
    UVs.Set(I1, 0, FVector2f(0.002f, 0.098f));
    UVs.Set(I2, 0, FVector2f(0.000f, 0.100f));
    Description.CreateTriangle(Group, {I0, I1, I2});
    CutMesh->CreateMeshDescription(0, MoveTemp(Description));
    CutMesh->CommitMeshDescription(0);
  }

  FString Summary;
  TestTrue(TEXT("写入合成风数据"),
           ApplySyntheticSpeedTreeWind(CutMesh, EPlantSyntheticWind::Fern,
                                       &CardReference, Summary));
  FMeshDescription *CutDescription = CutMesh->GetMeshDescription(0);
  if (!TestNotNull(TEXT("裁切网格描述存在"), CutDescription)) {
    return false;
  }
  FStaticMeshAttributes CutAttributes(*CutDescription);
  CutAttributes.Register(true);
  TVertexInstanceAttributesRef<FVector2f> CutUVs =
      CutAttributes.GetVertexInstanceUVs();
  float MinWeight = TNumericLimits<float>::Max();
  float MaxWeight = -TNumericLimits<float>::Max();
  for (const FVertexInstanceID InstanceID :
       CutDescription->VertexInstances().GetElementIDs()) {
    const float Weight = CutUVs.Get(InstanceID, 2).X;
    MinWeight = FMath::Min(MinWeight, Weight);
    MaxWeight = FMath::Max(MaxWeight, Weight);
  }
  TestTrue(TEXT("碎片权重按卡片尺度落在顶端（接近 1）"), MinWeight > 0.9f);
  TestTrue(TEXT("片内权重跨度接近 0（不再被拉成长条）"),
           (MaxWeight - MinWeight) < 0.05f);
  TestTrue(TEXT("Summary 记录卡片推导"),
           Summary.Contains(TEXT("权重按原始卡片推导")));
  TestTrue(TEXT("Summary 记录 UV0 迁移命中"),
           Summary.Contains(TEXT("UV0 迁移")));
  return true;
}

// SpeedTree frond 规则单测：叶轴（长条）与 3mm 内的子叶（小片）必须合并为同一张 frond 卡，
// 关闭开关时仍按连通片各建一张卡（对照）。
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHivePlantWindFrondClusterTest,
                                 "AssetHive.Plants.SyntheticWindFrondCluster",
                                 EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHivePlantWindFrondClusterTest::RunTest(const FString &Parameters) {
  UStaticMesh *Mesh = NewObject<UStaticMesh>(
      GetTransientPackage(), FName(TEXT("AssetHiveWindFrondProbe")), RF_Transient);
  FGCObjectScopeGuard MeshGuard(Mesh);
  Mesh->AddSourceModel();
  {
    FMeshDescription Description;
    FStaticMeshAttributes Attributes(Description);
    Attributes.Register();
    TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
    const FPolygonGroupID Group = Description.CreatePolygonGroup();
    Attributes.GetPolygonGroupMaterialSlotNames()[Group] =
        FName(TEXT("Material_0"));
    // 叶轴：0.2cm 宽、10cm 高的长条（中间留一排顶点与子叶相接）。
    const FVertexID Stem0 = Description.CreateVertex();
    const FVertexID Stem1 = Description.CreateVertex();
    const FVertexID Stem2 = Description.CreateVertex();
    const FVertexID Stem3 = Description.CreateVertex();
    const FVertexID Stem4 = Description.CreateVertex();
    const FVertexID Stem5 = Description.CreateVertex();
    Positions[Stem0] = FVector3f(0.0f, 0.0f, 0.0f);
    Positions[Stem1] = FVector3f(0.2f, 0.0f, 0.0f);
    Positions[Stem2] = FVector3f(0.0f, 0.0f, 5.0f);
    Positions[Stem3] = FVector3f(0.2f, 0.0f, 5.0f);
    Positions[Stem4] = FVector3f(0.0f, 0.0f, 10.0f);
    Positions[Stem5] = FVector3f(0.2f, 0.0f, 10.0f);
    const FVertexInstanceID StemI0 = Description.CreateVertexInstance(Stem0);
    const FVertexInstanceID StemI1 = Description.CreateVertexInstance(Stem1);
    const FVertexInstanceID StemI2 = Description.CreateVertexInstance(Stem2);
    const FVertexInstanceID StemI3 = Description.CreateVertexInstance(Stem3);
    const FVertexInstanceID StemI4 = Description.CreateVertexInstance(Stem4);
    const FVertexInstanceID StemI5 = Description.CreateVertexInstance(Stem5);
    Description.CreateTriangle(Group, {StemI0, StemI1, StemI3});
    Description.CreateTriangle(Group, {StemI0, StemI3, StemI2});
    Description.CreateTriangle(Group, {StemI2, StemI3, StemI5});
    Description.CreateTriangle(Group, {StemI2, StemI5, StemI4});
    // 子叶：根部与叶轴相距约 0.07cm（大于焊接阈值 0.001cm、小于 frond 合并阈值 0.1cm）。
    const FVertexID Leaf0 = Description.CreateVertex();
    const FVertexID Leaf1 = Description.CreateVertex();
    const FVertexID Leaf2 = Description.CreateVertex();
    const FVertexID Leaf3 = Description.CreateVertex();
    Positions[Leaf0] = FVector3f(0.25f, 0.0f, 4.95f);
    Positions[Leaf1] = FVector3f(2.2f, 0.0f, 4.95f);
    Positions[Leaf2] = FVector3f(2.2f, 0.0f, 5.05f);
    Positions[Leaf3] = FVector3f(0.25f, 0.0f, 5.05f);
    const FVertexInstanceID LeafI0 = Description.CreateVertexInstance(Leaf0);
    const FVertexInstanceID LeafI1 = Description.CreateVertexInstance(Leaf1);
    const FVertexInstanceID LeafI2 = Description.CreateVertexInstance(Leaf2);
    const FVertexInstanceID LeafI3 = Description.CreateVertexInstance(Leaf3);
    Description.CreateTriangle(Group, {LeafI0, LeafI1, LeafI2});
    Description.CreateTriangle(Group, {LeafI0, LeafI2, LeafI3});
    Mesh->CreateMeshDescription(0, MoveTemp(Description));
    Mesh->CommitMeshDescription(0);
  }

  FPlantWindCardReference SplitReference;
  TestTrue(TEXT("关闭 frond 分组时可推导卡片"),
           BuildPlantWindCardReference(Mesh, EPlantWindFrondMergeMode::None,
                                       SplitReference));
  TestEqual(TEXT("关闭 frond 分组：叶轴与子叶各自成卡"),
            SplitReference.Cards.Num(), 2);

  FPlantWindCardReference FrondReference;
  TestTrue(TEXT("开启 frond 分组时可推导卡片"),
           BuildPlantWindCardReference(Mesh, EPlantWindFrondMergeMode::FrondLike,
                                       FrondReference));
  TestEqual(TEXT("叶轴 + 子叶合并为同一张 frond 卡"),
            FrondReference.Cards.Num(), 1);
  if (FrondReference.Cards.Num() == 1) {
    TestTrue(TEXT("frond 主轴取叶轴方向 +Z"),
             FrondReference.Cards[0].Direction.Z > 0.99f);
    TestTrue(TEXT("frond 权重场按叶轴长度归一化"),
             FMath::IsNearlyEqual(FrondReference.Cards[0].MaxProjection, 10.0f,
                                  0.6f));
  }
  return true;
}

// Fern 预设单测：同一片叶被拆开的两个 nearly-coincident core（10cm / 8cm，Y 偏移
// 0.05cm）——Grass 叶片簇判定不合并（2 张卡），Fern v7 近重合 core 合并（1 张卡）。
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHivePlantWindFernMergeTest,
                                 "AssetHive.Plants.SyntheticWindFernMerge",
                                 EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHivePlantWindFernMergeTest::RunTest(const FString &Parameters) {
  UStaticMesh *Mesh = NewObject<UStaticMesh>(
      GetTransientPackage(), FName(TEXT("AssetHiveWindFernProbe")), RF_Transient);
  FGCObjectScopeGuard MeshGuard(Mesh);
  Mesh->AddSourceModel();
  {
    FMeshDescription Description;
    FStaticMeshAttributes Attributes(Description);
    Attributes.Register();
    TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
    const FPolygonGroupID Group = Description.CreatePolygonGroup();
    Attributes.GetPolygonGroupMaterialSlotNames()[Group] =
        FName(TEXT("Material_0"));
    auto AddBlade = [&Description, &Positions, &Group](float MinX, float MaxX,
                                                       float Height, float OffsetY) {
      const FVertexID V0 = Description.CreateVertex();
      const FVertexID V1 = Description.CreateVertex();
      const FVertexID V2 = Description.CreateVertex();
      const FVertexID V3 = Description.CreateVertex();
      Positions[V0] = FVector3f(MinX, OffsetY, 0.0f);
      Positions[V1] = FVector3f(MaxX, OffsetY, 0.0f);
      Positions[V2] = FVector3f(MaxX, OffsetY, Height);
      Positions[V3] = FVector3f(MinX, OffsetY, Height);
      const FVertexInstanceID I0 = Description.CreateVertexInstance(V0);
      const FVertexInstanceID I1 = Description.CreateVertexInstance(V1);
      const FVertexInstanceID I2 = Description.CreateVertexInstance(V2);
      const FVertexInstanceID I3 = Description.CreateVertexInstance(V3);
      Description.CreateTriangle(Group, {I0, I1, I2});
      Description.CreateTriangle(Group, {I0, I2, I3});
    };
    // 同一片叶被拆开的两半：X/Z 完全重合（根部 Y 偏移 0.05cm，近重合阈值内），
    // Fern v7 合并为同一风单元；Grass 的“主轴 + 短子叶”判定仍保持独立。
    AddBlade(0.0f, 0.2f, 10.0f, 0.0f);
    AddBlade(0.0f, 0.2f, 8.0f, 0.05f);
    Mesh->CreateMeshDescription(0, MoveTemp(Description));
    Mesh->CommitMeshDescription(0);
  }

  FPlantWindCardReference FrondLikeReference;
  TestTrue(TEXT("Grass 判定可推导卡片"),
           BuildPlantWindCardReference(Mesh, EPlantWindFrondMergeMode::FrondLike,
                                       FrondLikeReference));
  TestEqual(TEXT("Grass 判定：长度相近的相接叶片保持独立"),
            FrondLikeReference.Cards.Num(), 2);

  FPlantWindCardReference FernReference;
  TestTrue(TEXT("Fern 模式可推导卡片"),
           BuildPlantWindCardReference(Mesh,
                                       EPlantWindFrondMergeMode::ConnectedCluster,
                                       FernReference));
  TestEqual(TEXT("Fern 强合并：相接叶片并入同一风单元"),
            FernReference.Cards.Num(), 1);
  if (FernReference.Cards.Num() == 1) {
    TestTrue(TEXT("Fern 风单元主轴取最长叶方向 +Z"),
             FernReference.Cards[0].Direction.Z > 0.99f);
  }
  return true;
}

// Fern per-frond 单测（2026-10-07 v7）：4cm satellite 距叶轴 0.8cm 必须归入同一叶片；
// 3.8cm 外、长度 6cm 的独立叶片自身是 core，不得被并入（保持独立卡）。
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHivePlantWindFernWideGapTest,
                                 "AssetHive.Plants.SyntheticWindFernWideGap",
                                 EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHivePlantWindFernWideGapTest::RunTest(const FString &Parameters) {
  UStaticMesh *Mesh = NewObject<UStaticMesh>(
      GetTransientPackage(), FName(TEXT("AssetHiveWindFernGapProbe")), RF_Transient);
  FGCObjectScopeGuard MeshGuard(Mesh);
  Mesh->AddSourceModel();
  {
    FMeshDescription Description;
    FStaticMeshAttributes Attributes(Description);
    Attributes.Register();
    TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
    const FPolygonGroupID Group = Description.CreatePolygonGroup();
    Attributes.GetPolygonGroupMaterialSlotNames()[Group] =
        FName(TEXT("Material_0"));
    auto AddBlade = [&Description, &Positions, &Group](float MinX, float MaxX,
                                                       float Height) {
      const FVertexID V0 = Description.CreateVertex();
      const FVertexID V1 = Description.CreateVertex();
      const FVertexID V2 = Description.CreateVertex();
      const FVertexID V3 = Description.CreateVertex();
      Positions[V0] = FVector3f(MinX, 0.0f, 0.0f);
      Positions[V1] = FVector3f(MaxX, 0.0f, 0.0f);
      Positions[V2] = FVector3f(MaxX, 0.0f, Height);
      Positions[V3] = FVector3f(MinX, 0.0f, Height);
      const FVertexInstanceID I0 = Description.CreateVertexInstance(V0);
      const FVertexInstanceID I1 = Description.CreateVertexInstance(V1);
      const FVertexInstanceID I2 = Description.CreateVertexInstance(V2);
      const FVertexInstanceID I3 = Description.CreateVertexInstance(V3);
      Description.CreateTriangle(Group, {I0, I1, I2});
      Description.CreateTriangle(Group, {I0, I2, I3});
    };
    // 叶轴 10cm；4cm 小叶（低于 0.45*最长片 = 4.5cm，属 satellite）距叶轴 0.8cm，
    // v7 按最近 core + 方位归属并入叶轴；3.8cm 外的 6cm 卡片自身是 core，保持独立。
    AddBlade(0.0f, 0.2f, 10.0f);
    AddBlade(1.0f, 1.2f, 4.0f);
    AddBlade(5.0f, 5.2f, 6.0f);
    Mesh->CreateMeshDescription(0, MoveTemp(Description));
    Mesh->CommitMeshDescription(0);
  }

  FPlantWindCardReference FernReference;
  TestTrue(TEXT("Fern 模式可推导卡片"),
           BuildPlantWindCardReference(Mesh,
                                       EPlantWindFrondMergeMode::ConnectedCluster,
                                       FernReference));
  TestEqual(TEXT("8mm 根部间隙并入同一风单元，3.8cm 独立叶片保持独立"),
            FernReference.Cards.Num(), 2);

  FPlantWindCardReference FrondLikeReference;
  TestTrue(TEXT("Grass 判定可推导卡片"),
           BuildPlantWindCardReference(Mesh, EPlantWindFrondMergeMode::FrondLike,
                                       FrondLikeReference));
  TestEqual(TEXT("Grass 小距离判定不合并 8mm 间隙叶片"),
            FrondLikeReference.Cards.Num(), 3);
  return true;
}

// A 4 cm blade inside a 10 cm clump needs a moving tip and a grounded base.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHivePlantWindGrassHeightWeightTest,
                                 "AssetHive.Plants.SyntheticWindGrassHeightWeight",
                                 EAutomationTestFlags::EditorContext |
                                     EAutomationTestFlags::EngineFilter)
bool FAssetHivePlantWindGrassHeightWeightTest::RunTest(const FString &Parameters) {
  UStaticMesh *Mesh = NewObject<UStaticMesh>(
      GetTransientPackage(), FName(TEXT("AssetHiveWindGrassHeightProbe")), RF_Transient);
  FGCObjectScopeGuard MeshGuard(Mesh);
  Mesh->AddSourceModel();
  {
    FMeshDescription Description;
    FStaticMeshAttributes Attributes(Description);
    Attributes.Register();
    TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
    const FPolygonGroupID Group = Description.CreatePolygonGroup();
    Attributes.GetPolygonGroupMaterialSlotNames()[Group] =
        FName(TEXT("Material_0"));
    auto AddBlade = [&Description, &Positions, &Group](float MinX, float MaxX,
                                                       float Height) {
      const FVertexID V0 = Description.CreateVertex();
      const FVertexID V1 = Description.CreateVertex();
      const FVertexID V2 = Description.CreateVertex();
      const FVertexID V3 = Description.CreateVertex();
      Positions[V0] = FVector3f(MinX, 0.0f, 0.0f);
      Positions[V1] = FVector3f(MaxX, 0.0f, 0.0f);
      Positions[V2] = FVector3f(MaxX, 0.0f, Height);
      Positions[V3] = FVector3f(MinX, 0.0f, Height);
      const FVertexInstanceID I0 = Description.CreateVertexInstance(V0);
      const FVertexInstanceID I1 = Description.CreateVertexInstance(V1);
      const FVertexInstanceID I2 = Description.CreateVertexInstance(V2);
      const FVertexInstanceID I3 = Description.CreateVertexInstance(V3);
      Description.CreateTriangle(Group, {I0, I1, I2});
      Description.CreateTriangle(Group, {I0, I2, I3});
    };
    AddBlade(0.0f, 0.2f, 10.0f);
    AddBlade(5.0f, 5.2f, 4.0f);
    Mesh->CreateMeshDescription(0, MoveTemp(Description));
    Mesh->CommitMeshDescription(0);
  }

  FString Summary;
  TestTrue(TEXT("Grass 合成风写入成功"),
           ApplySyntheticSpeedTreeWind(Mesh, EPlantSyntheticWind::Branch1,
                                       /*CardReference=*/nullptr, Summary));
  FMeshDescription *Weighted = Mesh->GetMeshDescription(0);
  if (!TestNotNull(TEXT("写入后的 MeshDescription 存在"), Weighted)) {
    return false;
  }
  FStaticMeshAttributes WeightedAttributes(*Weighted);
  WeightedAttributes.Register(true);
  TVertexAttributesRef<FVector3f> WeightedPositions =
      WeightedAttributes.GetVertexPositions();
  TVertexInstanceAttributesRef<FVector2f> WeightUVs =
      WeightedAttributes.GetVertexInstanceUVs();
  if (!TestTrue(TEXT("UV2 权重通道已写入"), WeightUVs.GetNumChannels() >= 3)) {
    return false;
  }

  TMap<int32, float> WeightByZKey;
  TMap<int32, float> PhaseByXKey;
  TMap<int32, float> RippleByXZKey;
  TMap<int32, float> RippleMaxByX;
  for (const FVertexInstanceID InstanceID :
       Weighted->VertexInstances().GetElementIDs()) {
    const FVertexID VertexID = Weighted->GetVertexInstanceVertex(InstanceID);
    const FVector3f Position = WeightedPositions[VertexID];
    const int32 ZKey = FMath::RoundToInt(Position.Z * 10.0f);
    WeightByZKey.Add(ZKey, WeightUVs.Get(InstanceID, 2).X);
    // 两片叶分别位于 x≈0 与 x≈5，UV1.y 是摆动方向+振荡相位。
    PhaseByXKey.Add(FMath::RoundToInt(Position.X), WeightUVs.Get(InstanceID, 1).Y);
    // UV2.g 是 SpeedTree 的 ripple 权重（母材质按 G 通道缩放 ripple 项）。
    const float RippleValue = WeightUVs.Get(InstanceID, 2).Y;
    RippleByXZKey.Add(FMath::RoundToInt(Position.X) * 1000 +
                          FMath::RoundToInt(Position.Z),
                      RippleValue);
    float &RippleMax =
        RippleMaxByX.FindOrAdd(FMath::RoundToInt(Position.X), 0.0f);
    RippleMax = FMath::Max(RippleMax, RippleValue);
  }
  const float *RootWeight = WeightByZKey.Find(0);
  const float *ShortTopWeight = WeightByZKey.Find(40);
  const float *TallTopWeight = WeightByZKey.Find(100);
  if (!TestNotNull(TEXT("根部顶点权重存在"), RootWeight) ||
      !TestNotNull(TEXT("短叶顶端顶点权重存在"), ShortTopWeight) ||
      !TestNotNull(TEXT("高叶顶端顶点权重存在"), TallTopWeight)) {
    return false;
  }
  TestTrue(TEXT("根部权重为 0"), FMath::IsNearlyEqual(*RootWeight, 0.0f, 0.02f));
  TestTrue(TEXT("Short blade tips bend independently below the tall canopy"),
           *ShortTopWeight > .20f && *ShortTopWeight < .35f);
  TestTrue(TEXT("Tip reaches the native grass peak"), FMath::IsNearlyEqual(*TallTopWeight, 0.87f, 0.02f));

  // 叶片间运动：SpeedTree 的 UV1.y 同时是摆动方向与振荡相位，同高不同叶必须错开，
  // 否则整簇同步摆动（用户反馈“运动太整体”）。
  const float *Blade1Phase = PhaseByXKey.Find(0);
  const float *Blade2Phase = PhaseByXKey.Find(5);
  if (!TestNotNull(TEXT("第一片叶相位存在"), Blade1Phase) ||
      !TestNotNull(TEXT("第二片叶相位存在"), Blade2Phase)) {
    return false;
  }
  TestTrue(TEXT("两片叶的 UV1.y（摆动方向+相位）必须错开"),
           FMath::Abs(*Blade1Phase - *Blade2Phase) > 0.05f);
  TestTrue(TEXT("抖动后摆动方向仍以生长方向为主（<25°）"),
           AssetHivePlantWind::DecodeDirection(*Blade1Phase).Z > 0.9f);

  // UV2.g（RippleWeight）：SpeedTree 把 ripple 权重写在 UV2.g，母材质用 G 通道缩放 ripple 项。
  // 权重恒 0 时整丛只剩 shared/branch1 运动（叶片“粘住”）；整片等权则叶基被一起推走
  // （整丛散成浮空碎片，2026-10-08 实测）。所以必须是“基部 0 → 顶端=每片叶幅度”。
  const float *Blade1RootRipple = RippleByXZKey.Find(0 * 1000 + 0);
  const float *Blade2RootRipple = RippleByXZKey.Find(5 * 1000 + 0);
  const float *Blade1MaxRipple = RippleMaxByX.Find(0);
  const float *Blade2MaxRipple = RippleMaxByX.Find(5);
  if (!TestNotNull(TEXT("第一片叶根部 ripple 存在"), Blade1RootRipple) ||
      !TestNotNull(TEXT("第二片叶根部 ripple 存在"), Blade2RootRipple) ||
      !TestNotNull(TEXT("第一片叶 ripple 峰值存在"), Blade1MaxRipple) ||
      !TestNotNull(TEXT("第二片叶 ripple 峰值存在"), Blade2MaxRipple)) {
    return false;
  }
  TestTrue(TEXT("叶片基部 UV2.g 必须为 0（否则整片被推离草丛）"),
           *Blade1RootRipple <= 0.02f && *Blade2RootRipple <= 0.02f);
  TestTrue(TEXT("叶尖 UV2.g 落在 SpeedTree 实测幅度区间 0.60~0.90"),
           *Blade1MaxRipple >= 0.55f && *Blade1MaxRipple <= 0.91f &&
               *Blade2MaxRipple >= 0.55f && *Blade2MaxRipple <= 0.91f);
  TestTrue(TEXT("两片叶的 ripple 幅度必须错开"),
           FMath::Abs(*Blade1MaxRipple - *Blade2MaxRipple) > 0.01f);
  // A local bend needs a usable lever even on a short herb. A zero-length lever
  // removes leaf travel in the material when it restores the branch length.
  for (const auto Style : {EPlantSyntheticWind::Branch1, EPlantSyntheticWind::Herb}) {
    const auto Motion = AssetHivePlantWind::MotionAmplitudes(Style);
    TestTrue(TEXT("Local layer has a faster clock than the shared support"), Motion.Primary.Speed > Motion.Shared.Speed);
    TestTrue(TEXT("Local lever spans at least one percent of plant height"),
             Motion.Primary.Stretch * Motion.ScanResponse / Motion.ReferenceHeight > .01f);
  }
  // Re-bake as a shrub and decode the actual 14-bit material payload.
  if (!TestTrue(TEXT("Bush writes both branch layers"),
                ApplySyntheticSpeedTreeWind(Mesh, EPlantSyntheticWind::Branch1Branch2UV3, nullptr, Summary))) return false;
  FMeshDescription *Bush = Mesh->GetMeshDescription(0);
  FStaticMeshAttributes BushAttributes(*Bush);
  const auto BushUVs = BushAttributes.GetVertexInstanceUVs();
  if (!TestEqual(TEXT("Bush has UV0 through UV3"), BushUVs.GetNumChannels(), 4)) return false;
  float LargestDifference = 0.f;
  float MaxChildWeight = 0.f;
  for (const FVertexInstanceID Id : Bush->VertexInstances().GetElementIDs()) {
    const float ParentWeight = BushUVs.Get(Id, 2).X;
    const float ChildWeight = (AssetHivePlantWind::UV3Word(BushUVs.Get(Id, 3).X) % 256) / 255.f;
    MaxChildWeight = FMath::Max(MaxChildWeight, ChildWeight);
    LargestDifference = FMath::Max(LargestDifference, FMath::Abs(ParentWeight - ChildWeight));
    if (BushAttributes.GetVertexPositions()[Bush->GetVertexInstanceVertex(Id)].Z == 0.f) {
      TestTrue(TEXT("Both layers pin the root"), ParentWeight == 0.f && ChildWeight == 0.f);
    }
  }
  TestTrue(TEXT("Branch2 has its own active weight gradient"), MaxChildWeight > 0.5f && LargestDifference > 0.25f);
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveWindUnusedSourceVerticesTest, "AssetHive.Plants.SyntheticWindUnusedSourceVertices",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveWindUnusedSourceVerticesTest::RunTest(const FString &Parameters) {
  FMeshDescription Mesh;
  FStaticMeshAttributes Attributes(Mesh); Attributes.Register();
  auto Positions=Attributes.GetVertexPositions();
  const auto Group=Mesh.CreatePolygonGroup();
  const FVector3f Points[2][3]={{FVector3f(0,0,0),FVector3f(1,0,0),FVector3f(0,1,0)},
      {FVector3f(3,0,1),FVector3f(4,0,1),FVector3f(3,1,1)}};
  for (const auto& Face : Points) {
    TArray<FVertexInstanceID> Corners;
    for (const auto& Point : Face) {
      const auto Vertex=Mesh.CreateVertex(); Positions[Vertex]=Point;
      Corners.Add(Mesh.CreateVertexInstance(Vertex));
    }
    Mesh.CreateTriangle(Group,Corners);
  }
  const auto Unused=Mesh.CreateVertex(); Positions[Unused]=FVector3f(6,0,0);
  const auto OtherUnused=Mesh.CreateVertex(); Positions[OtherUnused]=FVector3f(5.5,0,0);
  const auto Duplicate=Mesh.CreateVertex(); Positions[Duplicate]=Positions[Unused];
  const TArray<FVertexInstanceID> DegenerateCorners{Mesh.CreateVertexInstance(Unused),
      Mesh.CreateVertexInstance(Duplicate),Mesh.CreateVertexInstance(OtherUnused)};
  Mesh.CreateTriangle(Group,DegenerateCorners);
  FPlantWindIslandParameters Islands;
  if (!TestTrue(TEXT("Compute source with unused control point"),ComputePlantWindIslands(Mesh,Islands,true))) return false;
  TestEqual(TEXT("Two actual cards and two retained unused points"),Islands.Num(),4);
  TestTrue(TEXT("A detector-degenerate triangle cannot join unused points"),
      Islands.IslandOfVertex[Unused.GetValue()]!=Islands.IslandOfVertex[OtherUnused.GetValue()]);
  auto VectorJson=[](double X,double Y,double Z) {
    return MakeShared<FJsonValueArray>(TArray<TSharedPtr<FJsonValue>>{
        MakeShared<FJsonValueNumber>(X),MakeShared<FJsonValueNumber>(Y),MakeShared<FJsonValueNumber>(Z)});
  };
  auto MakeVariant=[&]() {
    auto Variant=MakeShared<FJsonObject>();
    auto Counts=MakeShared<FJsonObject>(); Counts->SetNumberField(TEXT("noSurfaceIslands"),3);
    Variant->SetObjectField(TEXT("counts"),Counts);
    TArray<TSharedPtr<FJsonValue>> Rows;
    for (int32 I=0; I<5; ++I) {
      auto Row=MakeShared<FJsonObject>(); Row->SetNumberField(TEXT("island"),I);
      Row->SetField(TEXT("boundsCenter"),I==0 ? VectorJson(.5/6.,.5,0.) : I==1 ?
          VectorJson(3.5/6.,.5,1.) : VectorJson(1.,0.,0.));
      Row->SetStringField(TEXT("attachMethod"),I<2 ? TEXT("support") : TEXT("noSurface"));
      Row->SetBoolField(TEXT("influence"),I<2); Row->SetBoolField(TEXT("terminal"),I<2);
      Row->SetArrayField(TEXT("layers"),{MakeShared<FJsonValueString>(TEXT("Shared"))});
      if (I<2) {
        const TArray<TSharedPtr<FJsonValue>> Axis{VectorJson(0.,0.,0.),VectorJson(0.,0.,1.)};
        Row->SetArrayField(TEXT("primary"),Axis); Row->SetArrayField(TEXT("blade"),Axis);
        Row->SetNumberField(TEXT("secondary"),-1.);
        Row->SetNumberField(TEXT("primaryAttachment"),I==0 ? .3 : .7);
        Row->SetNumberField(TEXT("secondaryAttachment"),-1.);
      }
      Rows.Add(MakeShared<FJsonValueObject>(Row));
    }
    Variant->SetArrayField(TEXT("bindings"),Rows); return Variant;
  };
  TArray<FHerbWindBinding> Result; FString Error;
  auto Variant=MakeVariant();
  TestTrue(TEXT("Missing unused detector point does not reject real surfaces"),
      ReadPlantLayerBindings(*Variant,Mesh,Islands,Result,Error,FString()));
  TestEqual(TEXT("Bindings retain native island indexing"),Result.Num(),4);
  if (Result.Num()==4) {
    TestEqual(TEXT("First real card keeps its actual attachment"),
        Result[Islands.IslandOfVertex[0]].PrimaryAttachment,.3f);
    TestEqual(TEXT("Second real card keeps its actual attachment"),
        Result[Islands.IslandOfVertex[3]].PrimaryAttachment,.7f);
    TestEqual(TEXT("Unused native vertex has no local wind axis"),
        Result[Islands.IslandOfVertex[Unused.GetValue()]].Primary.Length(),0.f);
  }
  Variant=MakeVariant();
  auto CulmAxis=MakeShared<FJsonObject>();
  CulmAxis->SetField(TEXT("base"),VectorJson(0.,0.,0.));
  CulmAxis->SetField(TEXT("tip"),VectorJson(0.,0.,1.));
  CulmAxis->SetStringField(TEXT("weightProfile"),TEXT("cantilever"));
  Variant->GetArrayField(TEXT("bindings"))[0]->AsObject()->SetObjectField(TEXT("primary"),CulmAxis);
  TestTrue(TEXT("Long culm profile is read from the original axis"),
      ReadPlantLayerBindings(*Variant,Mesh,Islands,Result,Error,FString()));
  if (Result.Num()==4) {
    const auto& Axis=Result[Islands.IslandOfVertex[0]].Primary;
    TestTrue(TEXT("Culm root remains fixed"),Axis.PrimaryWeight(0.f)==0.f);
    TestTrue(TEXT("Culm bend slope increases toward the tip"),
        Axis.PrimaryWeight(.9f)-Axis.PrimaryWeight(.8f) > Axis.PrimaryWeight(.6f)-Axis.PrimaryWeight(.5f));
    TestTrue(TEXT("Culm endpoint retains its original peak"),FMath::IsNearlyEqual(Axis.PrimaryWeight(1.f),.7f));
    const auto& Legacy=Result[Islands.IslandOfVertex[3]].Primary;
    TestEqual(TEXT("Unmarked axes retain the original weight contract"),
        Legacy.PrimaryWeight(.7f),.70f*FMath::SmoothStep(.025f,1.f,.7f));
  }
  CulmAxis->SetStringField(TEXT("weightProfile"),TEXT("unknown"));
  TestFalse(TEXT("Unknown culm profiles cannot silently bake the wrong field"),
      ReadPlantLayerBindings(*Variant,Mesh,Islands,Result,Error,FString()));
  Variant=MakeVariant(); Variant->GetObjectField(TEXT("counts"))->SetNumberField(TEXT("noSurfaceIslands"),1);
  TestFalse(TEXT("A real surface count mismatch remains rejected"),
      ReadPlantLayerBindings(*Variant,Mesh,Islands,Result,Error,FString()));
  Variant=MakeVariant(); Variant->GetArrayField(TEXT("bindings"))[2]->AsObject()->SetBoolField(TEXT("influence"),true);
  TestFalse(TEXT("An active row cannot be discarded as unused"),
      ReadPlantLayerBindings(*Variant,Mesh,Islands,Result,Error,FString()));
  Variant=MakeVariant();
  Variant->GetArrayField(TEXT("bindings"))[1]->AsObject()->SetField(TEXT("boundsCenter"),VectorJson(.5/6.,.5,0.));
  TestFalse(TEXT("Actual source cards still require unique matches"),
      ReadPlantLayerBindings(*Variant,Mesh,Islands,Result,Error,FString()));
  Variant=MakeVariant();
  const auto Rows=Variant->GetArrayField(TEXT("bindings"));
  Variant->RemoveField(TEXT("bindings")); Variant->SetNumberField(TEXT("bindingCount"),5);
  Variant->SetArrayField(TEXT("bindingChunks"),{MakeShared<FJsonValueString>(TEXT("source.json"))});
  const FString Directory=FPaths::ProjectSavedDir()/TEXT("AssetHiveUnusedSourceTest")/FGuid::NewGuid().ToString(EGuidFormats::Digits);
  IFileManager::Get().MakeDirectory(*Directory,true);
  FString Json; FJsonSerializer::Serialize(Rows,TJsonWriterFactory<>::Create(&Json));
  IFileManager::Get().MakeDirectory(*(Directory/TEXT("_layer_data")),true);
  const FString File=Directory/TEXT("_layer_data/source.json");
  FFileHelper::SaveStringToFile(Json,*File);
  TestTrue(TEXT("Chunked rows use the same surface-only validation"),
      ReadPlantLayerBindings(*Variant,Mesh,Islands,Result,Error,Directory));
  TArray<TSharedPtr<FJsonValue>> Truncated=Rows; Truncated.Pop();
  FJsonSerializer::Serialize(Truncated,TJsonWriterFactory<>::Create(&Json));
  FFileHelper::SaveStringToFile(Json,*File);
  TestFalse(TEXT("Truncated chunks cannot hide missing hierarchy rows"),
      ReadPlantLayerBindings(*Variant,Mesh,Islands,Result,Error,Directory));
  IFileManager::Get().Delete(*File);
  IFileManager::Get().DeleteDirectory(*(Directory/TEXT("_layer_data")));
  IFileManager::Get().DeleteDirectory(*Directory);
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveWindLayerPrecisionTest, "AssetHive.Plants.SyntheticWindLayerFloatPrecision",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveWindLayerPrecisionTest::RunTest(const FString &Parameters) {
  auto MakeMesh=[](double SecondX) {
    FMeshDescription Mesh;
    FStaticMeshAttributes Attributes(Mesh); Attributes.Register();
    auto Positions=Attributes.GetVertexPositions();
    const auto Group=Mesh.CreatePolygonGroup();
    const FVector3f Points[2][3]={
        {FVector3f(float(100.000049),0,0),FVector3f(101,0,0),FVector3f(100,0,1)},
        {FVector3f(float(SecondX),0,0),FVector3f(99,0,0),FVector3f(100,0,-1)}};
    for (int32 Face=0; Face<2; ++Face) {
      TArray<FVertexInstanceID> Corners;
      for (const auto& P : Points[Face]) {
        const auto V=Mesh.CreateVertex(); Positions[V]=P;
        Corners.Add(Mesh.CreateVertexInstance(V));
      }
      Mesh.CreateTriangle(Group,Corners);
    }
    return Mesh;
  };
  auto Mesh=MakeMesh(100.0000499);
  FPlantWindIslandParameters Strict,Restored,Replay;
  TestTrue(TEXT("Compute strict source cells"),ComputePlantWindIslands(Mesh,Strict,true));
  TestEqual(TEXT("Float conversion splits a shared detector cell"),Strict.Num(),2);
  float Epsilon=0.f;
  TestTrue(TEXT("Restore exact declared island count"),ComputePlantLayerSourceIslands(Mesh,1,Restored,Epsilon));
  TestEqual(TEXT("Micron weld restores one component"),Restored.Num(),1);
  TestTrue(TEXT("Precision recovery is explicit and bounded"),Epsilon>0.f && Epsilon<=2e-4f);
  ComputePlantWindIslands(Mesh,Replay,true,Epsilon);
  TestTrue(TEXT("Bake replays the identical partition"),Restored.IslandOfVertex==Replay.IslandOfVertex);
  auto Separate=MakeMesh(100.001);
  ComputePlantLayerSourceIslands(Separate,1,Restored,Epsilon);
  TestEqual(TEXT("Real separate geometry remains separate"),Restored.Num(),2);
  TestEqual(TEXT("Unrecoverable count keeps strict rejection"),Epsilon,0.f);
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveWindLodReuseTest, "AssetHive.Plants.SyntheticWindLod0Reuse",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveWindLodReuseTest::RunTest(const FString &Parameters) {
  UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
  FGCObjectScopeGuard Guard(Mesh);
  const FVector3f Points[2][3] = {
      {FVector3f(0,0,0), FVector3f(10,0,0), FVector3f(0,0,10)},
      {FVector3f(0,0,4), FVector3f(1,0,4), FVector3f(0,0,5)}};
  for (int32 Lod=0; Lod<2; ++Lod) {
    Mesh->AddSourceModel();
    FMeshDescription Description;
    FStaticMeshAttributes Attributes(Description);
    Attributes.Register();
    auto Positions=Attributes.GetVertexPositions();
    auto UVs=Attributes.GetVertexInstanceUVs();
    UVs.SetNumChannels(1);
    const auto Group=Description.CreatePolygonGroup();
    TArray<FVertexInstanceID> Corners;
    for (int32 K=0; K<3; ++K) {
      const auto V=Description.CreateVertex();
      Positions[V]=Points[Lod][K];
      const auto VI=Description.CreateVertexInstance(V);
      UVs.Set(VI,0,FVector2f(Points[Lod][K].X/10.f,Points[Lod][K].Z/10.f));
      Corners.Add(VI);
    }
    Description.CreateTriangle(Group,Corners);
    Mesh->CreateMeshDescription(Lod,MoveTemp(Description));
    Mesh->CommitMeshDescription(Lod);
  }
  // 两级源网格仅有 UV0，低 LOD 不含原叶尖；单独拟合局部渐变会改变原始风权重。
  const FString Json=TEXT("{\"primaryAxes\":[{\"base\":[0,0,0],\"tip\":[0,0,1]}],"
      "\"secondaryAxes\":[{\"base\":[0,0,0],\"tip\":[0,0,1]}],"
      "\"bindings\":[{\"island\":0,\"boundsCenter\":[0.5,0,0.5],\"primary\":0,\"secondary\":0,"
      "\"primaryAttachment\":-1,\"secondaryAttachment\":-1,\"terminal\":true,\"blade\":[[0,0,0],[0,0,1]]}]}");
  TSharedPtr<FJsonObject> Layer;
  if (!TestTrue(TEXT("Read LOD0 binding fixture"),FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json),Layer))) return false;
  FPlantWindCardReference Reference;
  if (!TestTrue(TEXT("Bind only LOD0"),BuildPlantWindCardReference(Mesh,EPlantWindFrondMergeMode::None,
      Reference,false,false,Layer.Get()))) return false;
  Reference.bAssetUsesBranch2=true;
  FPlantBranch2Bounds Bounds;
  Bounds.Min.Z=0.f; Bounds.Max.Z=.64f;
  FString Summary;
  if (!TestTrue(TEXT("Bake both LODs"),ApplySyntheticSpeedTreeWind(Mesh,EPlantSyntheticWind::Herb,&Reference,Summary,Bounds))) return false;
  const float Gain=AssetHivePlantWind::PackGrassRippleWeight(FVector3f::ZeroVector);
  FStaticMeshAttributes Low(*Mesh->GetMeshDescription(1));
  const auto UVs=Low.GetVertexInstanceUVs();
  TestEqual(TEXT("LOD1 gains UV0 through UV3"),UVs.GetNumChannels(),4);
  for (const auto VI : Mesh->GetMeshDescription(1)->VertexInstances().GetElementIDs()) {
    const auto P=Low.GetVertexPositions()[Mesh->GetMeshDescription(1)->GetVertexInstanceVertex(VI)];
    const float Fraction=P.Z/10.f;
    TestTrue(TEXT("LOD1 keeps texture UV0"),UVs.Get(VI,0).Equals(FVector2f(P.X/10.f,Fraction),1.e-6f));
    TestTrue(TEXT("Branch1 interpolates LOD0 weights"),FMath::IsNearlyEqual(UVs.Get(VI,2).X,.70f*Fraction,1.e-5f));
    TestTrue(TEXT("Ripple interpolates LOD0 weights"),FMath::IsNearlyEqual(UVs.Get(VI,2).Y,Gain*Fraction,1.e-5f));
    const auto Packed=UVs.Get(VI,3);
    const int32 ChildCode=AssetHivePlantWind::UV3Word(Packed.X)%256;
    const int32 RippleCode=AssetHivePlantWind::RippleNibble(Packed.X,1) |
        (AssetHivePlantWind::RippleNibble(Packed.Y,0)<<4);
    TestTrue(TEXT("Branch2 is re-encoded after interpolation"),FMath::Abs(ChildCode/255.f-Fraction)<=1.f/255.f);
    TestEqual(TEXT("Mode2 carries interpolated Ripple"),RippleCode,FMath::RoundToInt(Gain*Fraction*255.f));
    for (int32 Channel=0; Channel<4; ++Channel) TestFalse(TEXT("Baked UV is finite"),UVs.Get(VI,Channel).ContainsNaN());
  }
  const TSet<int32> SharedOnly={1};
  TestTrue(TEXT("Billboard policy overrides the reusable local field"),
      ApplySyntheticSpeedTreeWind(Mesh,EPlantSyntheticWind::Herb,&Reference,Summary,Bounds,false,&SharedOnly));
  FStaticMeshAttributes Billboard(*Mesh->GetMeshDescription(1));
  const auto BillboardUV=Billboard.GetVertexInstanceUVs();
  for (const auto VI : Mesh->GetMeshDescription(1)->VertexInstances().GetElementIDs()) {
    TestTrue(TEXT("Billboard has zero Branch1 and Ripple"),BillboardUV.Get(VI,2).IsNearlyZero());
    const auto Packed=BillboardUV.Get(VI,3);
    TestEqual(TEXT("Billboard has zero Branch2"),AssetHivePlantWind::UV3Word(Packed.X)%256,0);
    TestEqual(TEXT("Billboard has zero remapped Ripple"),
        AssetHivePlantWind::RippleNibble(Packed.X,1)|(AssetHivePlantWind::RippleNibble(Packed.Y,0)<<4),0);
  }
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveWindRootInterpolationTest, "AssetHive.Plants.SyntheticWindRootInterpolation",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveWindRootInterpolationTest::RunTest(const FString &Parameters) {
  UStaticMesh* Mesh=NewObject<UStaticMesh>(GetTransientPackage(),NAME_None,RF_Transient);
  FGCObjectScopeGuard Guard(Mesh);
  const FVector3f Points[2][3]={
      {FVector3f(0,0,0),FVector3f(1,0,0),FVector3f(0,0,10)},
      {FVector3f(0,0,.05f),FVector3f(.01f,0,.05f),FVector3f(0,0,.06f)}};
  for (int32 Lod=0; Lod<2; ++Lod) {
    Mesh->AddSourceModel(); FMeshDescription Description;
    FStaticMeshAttributes Attributes(Description); Attributes.Register();
    auto Positions=Attributes.GetVertexPositions(); auto UV=Attributes.GetVertexInstanceUVs(); UV.SetNumChannels(1);
    const auto Group=Description.CreatePolygonGroup(); TArray<FVertexInstanceID> Corners;
    for (const auto& P : Points[Lod]) {
      const auto V=Description.CreateVertex(); Positions[V]=P;
      const auto VI=Description.CreateVertexInstance(V); UV.Set(VI,0,FVector2f(P.X,P.Z/10.f)); Corners.Add(VI);
    }
    Description.CreateTriangle(Group,Corners); Mesh->CreateMeshDescription(Lod,MoveTemp(Description)); Mesh->CommitMeshDescription(Lod);
  }
  const FString Json=TEXT("{\"primaryAxes\":[{\"base\":[0,0,0],\"tip\":[0,0,1]}],")
      TEXT("\"secondaryAxes\":[{\"base\":[0,0,0],\"tip\":[0,0,1]}],")
      TEXT("\"bindings\":[{\"island\":0,\"boundsCenter\":[0.5,0,0.5],\"primary\":0,\"secondary\":0,")
      TEXT("\"primaryAttachment\":1,\"secondaryAttachment\":1,\"terminal\":true,\"blade\":[[0,0,0],[0,0,1]],")
      TEXT("\"rootContact\":{\"center\":[0,0,0],\"innerHeight\":0.02,\"outerHeight\":0.08}}]}");
  TSharedPtr<FJsonObject> Layer;
  if (!TestTrue(TEXT("Read measured root fixture"),FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json),Layer))) return false;
  FPlantWindCardReference Reference;
  if (!TestTrue(TEXT("Bind original coarse triangle"),BuildPlantWindCardReference(Mesh,EPlantWindFrondMergeMode::None,
      Reference,false,false,Layer.Get()))) return false;
  Reference.bAssetUsesBranch2=true; FPlantBranch2Bounds Bounds; Bounds.Min.Z=0.f; Bounds.Max.Z=.64f;
  FString Summary;
  if (!TestTrue(TEXT("Transfer original wind to new interior root vertices"),ApplySyntheticSpeedTreeWind(Mesh,
      EPlantSyntheticWind::Herb,&Reference,Summary,Bounds))) return false;
  const auto SourceUV=FStaticMeshConstAttributes(*Mesh->GetMeshDescription(0)).GetVertexInstanceUVs();
  TestTrue(TEXT("Original triangle retains moving corners outside the measured root"),
      SourceUV.Get(FVertexInstanceID(1),2).X>.69f && SourceUV.Get(FVertexInstanceID(2),2).X>.69f);
  const auto TargetUV=FStaticMeshConstAttributes(*Mesh->GetMeshDescription(1)).GetVertexInstanceUVs();
  for (const auto VI : Mesh->GetMeshDescription(1)->VertexInstances().GetElementIDs()) {
    TestTrue(TEXT("Interior root stays fixed in Branch1 and Ripple"),TargetUV.Get(VI,2).IsNearlyZero());
    const auto Packed=TargetUV.Get(VI,3);
    TestEqual(TEXT("Interior root stays fixed in Branch2"),AssetHivePlantWind::UV3Word(Packed.X)%256,0);
    TestEqual(TEXT("Interior root stays fixed in remapped Ripple"),
        AssetHivePlantWind::RippleNibble(Packed.X,1)|(AssetHivePlantWind::RippleNibble(Packed.Y,0)<<4),0);
    TestEqual(TEXT("Root correction preserves texture UV0"),TargetUV.Get(VI,0),FVector2f(Points[1][VI.GetValue()].X,Points[1][VI.GetValue()].Z/10.f));
  }
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveWindLodRootEdgeTest, "AssetHive.Plants.SyntheticWindLodRootEdge",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveWindLodRootEdgeTest::RunTest(const FString& Parameters) {
  UStaticMesh* Mesh=NewObject<UStaticMesh>(GetTransientPackage(),NAME_None,RF_Transient);
  FGCObjectScopeGuard Guard(Mesh);
  const FVector3f Points[2][3]={
      {FVector3f(-1,0,0),FVector3f(1,0,0),FVector3f(0,0,10)},
      {FVector3f(-3,0,0),FVector3f(3,0,0),FVector3f(0,0,10)}};
  for (int32 Lod=0; Lod<2; ++Lod) {
    Mesh->AddSourceModel(); FMeshDescription Description;
    FStaticMeshAttributes Attributes(Description); Attributes.Register();
    auto Positions=Attributes.GetVertexPositions(); auto UV=Attributes.GetVertexInstanceUVs(); UV.SetNumChannels(1);
    const auto Group=Description.CreatePolygonGroup(); TArray<FVertexInstanceID> Corners;
    for (const auto P : Points[Lod]) {
      const auto V=Description.CreateVertex(); Positions[V]=P;
      const auto VI=Description.CreateVertexInstance(V);
      UV.Set(VI,0,FVector2f((P.X+1.f)*.5f,P.Z*.1f)); Corners.Add(VI);
    }
    Description.CreateTriangle(Group,Corners);
    Mesh->CreateMeshDescription(Lod,MoveTemp(Description)); Mesh->CommitMeshDescription(Lod);
  }
  const FString Json=TEXT("{\"primaryAxes\":[{\"base\":[0.5,0,0],\"tip\":[0.5,0,1]}],")
      TEXT("\"secondaryAxes\":[{\"base\":[0.5,0,0],\"tip\":[0.5,0,1]}],")
      TEXT("\"bindings\":[{\"island\":0,\"boundsCenter\":[0.5,0,0.5],\"primary\":0,\"secondary\":0,")
      TEXT("\"primaryAttachment\":1,\"secondaryAttachment\":1,\"terminal\":true,\"blade\":[[0.5,0,0],[0.5,0,1]],")
      TEXT("\"rootContact\":{\"center\":[0.5,0,0],\"innerHeight\":0.12,\"outerHeight\":0.15}}]}");
  TSharedPtr<FJsonObject> Layer;
  if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json),Layer)) return false;
  FPlantWindCardReference Reference;
  if (!TestTrue(TEXT("Bind a measured source basal edge"),BuildPlantWindCardReference(Mesh,
      EPlantWindFrondMergeMode::None,Reference,false,false,Layer.Get()))) return false;
  Reference.bAssetUsesBranch2=true;
  FPlantBranch2Bounds Bounds; Bounds.Min.Z=0.f; Bounds.Max.Z=.64f; FString Summary;
  if (!TestTrue(TEXT("Bake a wider low LOD basal edge"),ApplySyntheticSpeedTreeWind(Mesh,
      EPlantSyntheticWind::Herb,&Reference,Summary,Bounds))) return false;
  const auto SourceUV=FStaticMeshConstAttributes(*Mesh->GetMeshDescription(0)).GetVertexInstanceUVs();
  TestTrue(TEXT("Source basal corners remain fixed and its apex still moves"),
      SourceUV.Get(FVertexInstanceID(0),2).IsNearlyZero() && SourceUV.Get(FVertexInstanceID(1),2).IsNearlyZero() &&
      SourceUV.Get(FVertexInstanceID(2),2).X>.69f);
  FMeshDescription* Target=Mesh->GetMeshDescription(1);
  FStaticMeshAttributes TargetAttributes(*Target); const auto TargetUV=TargetAttributes.GetVertexInstanceUVs();
  for (int32 I=0; I<2; ++I) {
    const FVertexInstanceID VI(I);
    TestTrue(TEXT("The real basal edge stays fixed even when its corners are outside the source root sphere"),TargetUV.Get(VI,2).IsNearlyZero());
    TestEqual(TEXT("Fixed edge retains original UV0"),TargetUV.Get(VI,0),FVector2f((Points[1][I].X+1.f)*.5f,0));
    TestEqual(TEXT("Fixed edge retains its original discrete wind axis"),TargetUV.Get(VI,1),TargetUV.Get(FVertexInstanceID(2),1));
    TestEqual(TEXT("Fixed edge has zero Branch2"),AssetHivePlantWind::UV3Word(TargetUV.Get(VI,3).X)%256,0);
    TestEqual(TEXT("Fixed edge has zero packed Ripple"),AssetHivePlantWind::RippleNibble(TargetUV.Get(VI,3).X,1)|
        (AssetHivePlantWind::RippleNibble(TargetUV.Get(VI,3).Y,0)<<4),0);
  }
  TestTrue(TEXT("Low LOD growing apex retains local wind"),TargetUV.Get(FVertexInstanceID(2),2).X>.69f);
  const TArray<int32> SameCard={0,0,0};
  TestEqual(TEXT("Both low LOD basal corners have an exact source witness"),PlantWindFixedLodRootEdgeCorners(*Target,Reference,SameCard).Num(),2);
  TestTrue(TEXT("A competing source card cannot be pinned through the root edge"),PlantWindFixedLodRootEdgeCorners(*Target,Reference,{0,1,0}).IsEmpty());
  for (int32 I=0; I<2; ++I) TargetUV.Set(FVertexInstanceID(I),0,FVector2f((Points[1][I].X+1.f)*.5f,.03f));
  TestTrue(TEXT("A spatial overlap without the original UV witness cannot pin the edge"),PlantWindFixedLodRootEdgeCorners(*Target,Reference,SameCard).IsEmpty());
  for (int32 I=0; I<2; ++I) TargetUV.Set(FVertexInstanceID(I),0,FVector2f((Points[1][I].X+1.f)*.5f,0));
  Reference.LayerBindings[0].RootContact.Y=.1f;
  TestTrue(TEXT("A root away from the original source boundary cannot pin an edge"),PlantWindFixedLodRootEdgeCorners(*Target,Reference,SameCard).IsEmpty());
  Reference.LayerBindings[0].RootContact.Y=0.f;
  Reference.LayerBindings[0].RootOuter=0.f;
  TestTrue(TEXT("An unprotected source cannot acquire a fabricated fixed edge"),PlantWindFixedLodRootEdgeCorners(*Target,Reference,SameCard).IsEmpty());
  Reference.LayerBindings[0].RootOuter=1.5f;
  auto Positions=TargetAttributes.GetVertexPositions(); Positions[FVertexID(0)].Z=-3.f; Positions[FVertexID(1)].Z=3.f;
  TestTrue(TEXT("A growing edge through the root retains its free endpoint"),PlantWindFixedLodRootEdgeCorners(*Target,Reference,SameCard).IsEmpty());
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveWindLodImportTest, "AssetHive.Plants.SyntheticWindLodReuseImport",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveWindLodImportTest::RunTest(const FString &Parameters) {
  FString Input;
  if (!FParse::Value(FCommandLine::Get(),TEXT("AssetHiveLodReuseInputs="),Input)) {
    AddInfo(TEXT("Supply -AssetHiveLodReuseInputs=<json> to check original Bridge LOD chains."));
    return true;
  }
  FString Json;
  TSharedPtr<FJsonObject> Fixture;
  if (!TestTrue(TEXT("Read original LOD inputs"),FFileHelper::LoadFileToString(Json,*Input) &&
      FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json),Fixture))) return false;
  const auto& Inputs=Fixture->GetArrayField(TEXT("assets"));
  auto& AssetTools=FModuleManager::LoadModuleChecked<FAssetToolsModule>(TEXT("AssetTools"));
  const FString Folder=TEXT("/Game/AssetHiveLodReuse_")+FGuid::NewGuid().ToString(EGuidFormats::Digits);
  TArray<TSharedPtr<FJsonValue>> Results;
  bool Success=true;
  for (int32 Index=0; Index<Inputs.Num(); ++Index) {
    const auto Data=Inputs[Index]->AsObject();
    const FString ManifestFile=Data->GetStringField(TEXT("manifest"));
    const FString VariantName=Data->GetStringField(TEXT("variant"));
    TSharedPtr<FJsonObject> Manifest;
    if (!FFileHelper::LoadFileToString(Json,*ManifestFile) ||
        !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json),Manifest)) { Success=false; continue; }
    const auto Variants=GetZionWindObject(Manifest,TEXT("variants"));
    const auto Layer=GetZionWindObject(Variants,*VariantName);
    if (!Layer) { Success=false; continue; }
    const auto& Files=Data->GetArrayField(TEXT("files"));
    UStaticMesh* Mesh=ImportStaticMeshAsset(AssetTools,Files[0]->AsString(),Folder,
        FString::Printf(TEXT("Source_%d"),Index),false);
    if (!TestNotNull(TEXT("Import original LOD0"),Mesh)) { Success=false; continue; }
    FGCObjectScopeGuard MeshGuard(Mesh);
    TArray<FPlantModelLodEntry> Lods;
    for (int32 Lod=1; Lod<Files.Num(); ++Lod) {
      FPlantModelLodEntry Entry; Entry.SourceFile=Files[Lod]->AsString(); Entry.LodIndex=Lod;
      Lods.Add(Entry);
    }
    Success&=TestEqual(TEXT("Import every original lower LOD"),
        ImportPlantCustomLods(AssetTools,Mesh,Lods,Folder,Mesh->GetName()),Lods.Num());
    TArray<TArray<FVector2f>> OriginalUV0;
    for (int32 Lod=0; Lod<Mesh->GetNumSourceModels(); ++Lod) {
      TArray<FVector2f>& Saved=OriginalUV0.AddDefaulted_GetRef();
      const auto* Description=Mesh->GetMeshDescription(Lod);
      if (!Description) continue;
      const auto UV=FStaticMeshConstAttributes(*Description).GetVertexInstanceUVs();
      if (UV.GetNumChannels()>0)
        for (const auto VI : Description->VertexInstances().GetElementIDs()) Saved.Add(UV.Get(VI,0));
    }
    FPlantWindCardReference Reference;
    if (!TestTrue(TEXT("Bind original LOD0 JSON"),BuildPlantWindCardReference(Mesh,
        EPlantWindFrondMergeMode::None,Reference,false,false,Layer.Get(),FPaths::GetPath(ManifestFile)))) {
      Success=false; ObjectTools::DeleteSingleObject(Mesh,false); continue;
    }
    bool HasSecondary=false;
    for (const auto& Pair : Variants->Values) {
      const auto Counts=GetZionWindObject(Pair.Value->AsObject(),TEXT("counts"));
      double Number=0.;
      HasSecondary|=Counts && Counts->TryGetNumberField(TEXT("branch2InfluencedIslands"),Number) && Number>0.;
    }
    Reference.bAssetUsesBranch2=HasSecondary;
    const TSet<int32> SharedOnlyLods=GetSharedOnlyPlantLods(Data);
    FString Summary;
    Success&=TestTrue(TEXT("Bake reused LOD0 wind into every source LOD"),
        ApplySyntheticSpeedTreeWind(Mesh,EPlantSyntheticWind::Herb,&Reference,Summary,GetPlantBranch2Bounds(*Variants),false,&SharedOnlyLods));
    for (int32 Lod=0; Lod<Mesh->GetNumSourceModels(); ++Lod) {
      auto* Description=Mesh->GetMeshDescription(Lod);
      if (!TestNotNull(TEXT("Source LOD exists"),Description)) { Success=false; continue; }
      FStaticMeshAttributes Attributes(*Description);
      const auto UVs=Attributes.GetVertexInstanceUVs();
      const int32 Required=HasSecondary ? 4 : 3;
      Success&=TestTrue(TEXT("Source LOD contains its own wind UV channels"),UVs.GetNumChannels()>=Required);
      int32 Corner=0;
      for (const auto VI : Description->VertexInstances().GetElementIDs()) {
        Success&=TestTrue(TEXT("Wind bake preserves each original texture UV0"),
            OriginalUV0[Lod].IsValidIndex(Corner) && OriginalUV0[Lod][Corner]==UVs.Get(VI,0));
        ++Corner;
      }
      bool Finite=true; float MaxBranch1=0.f, MaxRipple=0.f;
      for (const auto VI : Description->VertexInstances().GetElementIDs()) {
        for (int32 Channel=0; Channel<FMath::Min(Required,UVs.GetNumChannels()); ++Channel)
          Finite&=!UVs.Get(VI,Channel).ContainsNaN();
        if (UVs.GetNumChannels()>2) {
          MaxBranch1=FMath::Max(MaxBranch1,UVs.Get(VI,2).X);
          MaxRipple=FMath::Max(MaxRipple,UVs.Get(VI,2).Y);
        }
      }
      Success&=TestTrue(TEXT("Baked source LOD wind data is finite"),Finite);
      bool CheckRootEnvelope=false;
      Data->TryGetBoolField(TEXT("checkRootEnvelope"),CheckRootEnvelope);
      int32 RootEnvelopeVertices=0;
      if (CheckRootEnvelope && Lod>0) {
        const auto Positions=Attributes.GetVertexPositions();
        float HighestRoot=-TNumericLimits<float>::Max();
        for (const auto& Binding : Reference.LayerBindings)
          if (Binding.RootOuter>0.f) HighestRoot=FMath::Max(HighestRoot,Binding.RootContact.Z+Binding.RootInner);
        for (const auto VI : Description->VertexInstances().GetElementIDs()) {
          const auto P=Positions[Description->GetVertexInstanceVertex(VI)];
          if (P.Z>HighestRoot) continue;
          float Distance;
          const int32 Card=Reference.Surface.FindCardByUV(UVs.Get(VI,0),P,Distance);
          if (!Reference.LayerBindings.IsValidIndex(Card)) continue;
          const auto& Binding=Reference.LayerBindings[Card];
          if (Binding.RootOuter<=0.f || FVector3f::Dist(P,Binding.RootContact)>Binding.RootInner*.99f) continue;
          ++RootEnvelopeVertices;
          Success&=TestTrue(TEXT("Real cut vertex inside measured root remains fixed"),UVs.Get(VI,2).IsNearlyZero());
          if (UVs.GetNumChannels()>3) {
            const auto Packed=UVs.Get(VI,3);
            Success&=TestEqual(TEXT("Real root has zero Branch2 payload"),AssetHivePlantWind::UV3Word(Packed.X)%256,0);
            Success&=TestEqual(TEXT("Real root has zero remapped Ripple"),
                AssetHivePlantWind::RippleNibble(Packed.X,1)|(AssetHivePlantWind::RippleNibble(Packed.Y,0)<<4),0);
          }
        }
        Success&=TestTrue(TEXT("Actual cut fixture covers measured interior root vertices"),RootEnvelopeVertices>0);
      }
      const bool SharedOnlyProxy=SharedOnlyLods.Contains(Lod);
      Success&=TestTrue(TEXT("Billboard has no Branch1 or Ripple; geometry LODs keep active local weights"),
          SharedOnlyProxy ? MaxBranch1==0.f && MaxRipple==0.f : MaxBranch1>0.f);
      if (SharedOnlyProxy && UVs.GetNumChannels()>3) {
        for (const auto VI : Description->VertexInstances().GetElementIDs())
          Success&=TestEqual(TEXT("Billboard has zero Branch2 payload"),AssetHivePlantWind::UV3Word(UVs.Get(VI,3).X)%256,0);
      }
      Success&=TestTrue(TEXT("Packed wind UVs use full precision"),Mesh->GetSourceModel(Lod).BuildSettings.bUseFullPrecisionUVs);
      auto Row=MakeShared<FJsonObject>();
      Row->SetStringField(TEXT("id"),Data->GetStringField(TEXT("id")));
      Row->SetStringField(TEXT("variant"),VariantName);
      Row->SetNumberField(TEXT("lod"),Lod);
      Row->SetNumberField(TEXT("uvChannels"),UVs.GetNumChannels());
      Row->SetNumberField(TEXT("corners"),Description->VertexInstances().Num());
      Row->SetNumberField(TEXT("branch1Max"),MaxBranch1);
      Row->SetNumberField(TEXT("rippleMax"),MaxRipple);
      Row->SetBoolField(TEXT("finite"),Finite);
      Row->SetBoolField(TEXT("sharedOnlyProxy"),SharedOnlyProxy);
      Row->SetNumberField(TEXT("rootEnvelopeVertices"),RootEnvelopeVertices);
      bool DumpWindTriangles=false;
      Data->TryGetBoolField(TEXT("dumpWindTriangles"),DumpWindTriangles);
      if (DumpWindTriangles) {
        const auto Positions=Attributes.GetVertexPositions();
        TArray<TSharedPtr<FJsonValue>> WindTriangles;
        for (const auto Triangle : Description->Triangles().GetElementIDs()) {
          TArray<TSharedPtr<FJsonValue>> WindCorners;
          for (const auto VI : Description->GetTriangleVertexInstances(Triangle)) {
            const auto P=Positions[Description->GetVertexInstanceVertex(VI)];
            const auto OriginalUV=UVs.Get(VI,0);
            const auto LocalWind=UVs.Get(VI,2);
            const auto PackedWind=UVs.GetNumChannels()>3 ? UVs.Get(VI,3) : FVector2f::ZeroVector;
            TArray<TSharedPtr<FJsonValue>> WindCornerValues;
            for (const float Value : {P.X,P.Y,P.Z,OriginalUV.X,OriginalUV.Y,
                                      LocalWind.X,LocalWind.Y,PackedWind.X,PackedWind.Y})
              WindCornerValues.Add(MakeShared<FJsonValueNumber>(Value));
            WindCorners.Add(MakeShared<FJsonValueArray>(WindCornerValues));
          }
          WindTriangles.Add(MakeShared<FJsonValueArray>(WindCorners));
        }
        Row->SetArrayField(TEXT("windTriangles"),WindTriangles);
      }
      Results.Add(MakeShared<FJsonValueObject>(Row));
    }
    ObjectTools::DeleteSingleObject(Mesh,false);
  }
  FJsonSerializer::Serialize(Results,TJsonWriterFactory<>::Create(&Json));
  FFileHelper::SaveStringToFile(Json,*(Input+TEXT(".results.json")));
  return Success;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveWindMaterialTest, "AssetHive.Plants.SyntheticWindMaterialReimport",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveWindMaterialTest::RunTest(const FString &Parameters) {
  const FString Folder = TEXT("/Game/AssetHiveWindTest_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
  const auto Import = [&](EPlantSyntheticWind Style) {
    return CreatePlantMaterialInstance(Folder, TEXT("WindProbe"), nullptr, nullptr, nullptr, nullptr, nullptr,
        TEXT("atlas"), false, false, Style, TEXT("/Engine/EngineMaterials/DefaultMaterial.DefaultMaterial"));
  };
  UMaterialInstanceConstant *MI = Import(EPlantSyntheticWind::Branch1Branch2UV3);
  if (!TestNotNull(TEXT("Generated material instance"), MI)) return false;
  const auto HasSwitch = [&](const TCHAR *Name, bool Value) {
    return MI->GetStaticParameters().StaticSwitchParameters.ContainsByPredicate([&](const FStaticSwitchParameter &P) {
      return P.ParameterInfo.Name == FName(Name) && P.bOverride && P.Value == Value;
    });
  };
  TestTrue(TEXT("Shrub reads both layers"), HasSwitch(TEXT("SharedEnable"), true) &&
      HasSwitch(TEXT("Branch1Enable"), true) && HasSwitch(TEXT("Use Remapped UV3"), true));
  TestTrue(TEXT("Shrub enables the native Bush Hero leaf ripple"), HasSwitch(TEXT("RippleEnable"), true));
  MI->SetScalarParameterValueEditorOnly(FMaterialParameterInfo(TEXT("ArtistAdjustment")), 2.f);
  TestTrue(TEXT("Palm reuses instance"), Import(EPlantSyntheticWind::Palm) == MI);
  TestTrue(TEXT("Palm carries a frond and leaflet layer"), HasSwitch(TEXT("RippleEnable"), true) &&
      HasSwitch(TEXT("Branch2Enable"), true) && HasSwitch(TEXT("Use Remapped UV3"), true));
  Import(EPlantSyntheticWind::None);
  TestFalse(TEXT("None releases the generated ripple override"), HasSwitch(TEXT("RippleEnable"), true));
  TestFalse(TEXT("None releases the generated bend"), MI->ScalarParameterValues.ContainsByPredicate(
      [](const FScalarParameterValue &P) { return P.ParameterInfo.Name == TEXT("SharedBend"); }));
  TestTrue(TEXT("Other edits survive reimport"), MI->ScalarParameterValues.ContainsByPredicate(
      [](const FScalarParameterValue &P) { return P.ParameterInfo.Name == TEXT("ArtistAdjustment"); }));
  ObjectTools::DeleteSingleObject(MI, false);
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveBillboardMaterialTest, "AssetHive.Plants.BillboardMaterialAndSections",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveBillboardMaterialTest::RunTest(const FString &Parameters) {
  for (const FString Family : {TEXT("Grass"), TEXT("Bush"), TEXT("Tree"), TEXT("Micro")}) {
    const FString Root = TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_") + Family;
    TestEqual(Family + TEXT(" Billboard parent"), ResolvePlantBillboardParentPath(Root + TEXT("_ST_VT.MI_Env_") + Family + TEXT("_ST_VT")),
        Root + TEXT("_Billboard_ST_VT.MI_Env_") + Family + TEXT("_Billboard_ST_VT"));
  }
  const FString Folder = TEXT("/Game/AssetHiveBillboardTest_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
  const FString ParentPath = Folder / TEXT("MI_Probe_ST.MI_Probe_ST");
  const FString BillboardPath = ResolvePlantBillboardParentPath(ParentPath);
  UMaterialInterface *Default = UMaterial::GetDefaultMaterial(MD_Surface);
  auto *Parent = NewObject<UMaterialInstanceConstant>(CreatePackage(*FPackageName::ObjectPathToPackageName(ParentPath)), TEXT("MI_Probe_ST"), RF_Public | RF_Standalone);
  Parent->SetParentEditorOnly(Default);
  auto *BillboardParent = NewObject<UMaterialInstanceConstant>(CreatePackage(*FPackageName::ObjectPathToPackageName(BillboardPath)), TEXT("MI_Probe_Billboard_ST"), RF_Public | RF_Standalone);
  BillboardParent->SetParentEditorOnly(Default);
  FinalizeImportedAsset(Parent);
  FinalizeImportedAsset(BillboardParent);
  UTexture *AtlasTexture = LoadObject<UTexture>(nullptr, TEXT("/Engine/EngineResources/DefaultTexture.DefaultTexture"));
  UTexture *BillboardTexture = LoadObject<UTexture>(nullptr, TEXT("/Engine/EngineResources/WhiteSquareTexture.WhiteSquareTexture"));
  if (!TestTrue(TEXT("Distinct texture fixtures"), AtlasTexture && BillboardTexture && AtlasTexture != BillboardTexture)) return false;
  auto *Atlas = CreatePlantMaterialInstance(Folder, TEXT("Probe"), AtlasTexture, nullptr, nullptr, nullptr, nullptr,
      TEXT("atlas"), false, false, EPlantSyntheticWind::Herb, ParentPath, false, 100.f);
  const auto Import = [&](bool bMicro) {
    return CreatePlantMaterialInstance(Folder, TEXT("Probe"), BillboardTexture, nullptr, nullptr, nullptr, nullptr,
        TEXT("billboard"), false, false, bMicro ? EPlantSyntheticWind::None : EPlantSyntheticWind::Herb,
        ParentPath, false, 100.f, nullptr, {}, false, bMicro);
  };
  auto *Billboard = Import(false);
  if (!TestTrue(TEXT("Dedicated child and parent"), Atlas && Billboard && Atlas != Billboard && Billboard->Parent == BillboardParent && Atlas->Parent == Parent)) return false;
  const auto HasSwitch = [&](FName Name, bool Value) {
    return Billboard->GetStaticParameters().StaticSwitchParameters.ContainsByPredicate([&](const FStaticSwitchParameter &P) {
      return P.ParameterInfo.Name == Name && P.bOverride && P.Value == Value;
    });
  };
  TestTrue(TEXT("Only Shared enabled"), HasSwitch(TEXT("SharedEnable"), true));
  for (FName Name : {FName(TEXT("Branch1Enable")), FName(TEXT("Branch2Enable")), FName(TEXT("RippleEnable")), FName(TEXT("RippleShimmerEnable")), FName(TEXT("Interactive"))})
    TestTrue(Name.ToString() + TEXT(" disabled"), HasSwitch(Name, false));
  const FMaterialParameterInfo Diffuse{FName(*UAssetHiveSettings::GetPlantDiffuseParameter())};
  UTexture *A = nullptr, *B = nullptr;
  TestTrue(TEXT("Billboard owns its texture"), Atlas->GetTextureParameterValue(Diffuse, A) && Billboard->GetTextureParameterValue(Diffuse, B) && A == AtlasTexture && B == BillboardTexture);
  float AtlasBend = 0.f, BillboardBend = 0.f;
  TestTrue(TEXT("Shared matches the normal LOD preset"), Atlas->GetScalarParameterValue(FMaterialParameterInfo(TEXT("SharedBend")), AtlasBend) &&
      Billboard->GetScalarParameterValue(FMaterialParameterInfo(TEXT("SharedBend")), BillboardBend) && AtlasBend == BillboardBend);
  UStaticMesh *Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
  Mesh->GetStaticMaterials().Add(FStaticMaterial(Atlas, TEXT("Atlas"), TEXT("Atlas")));
  for (int32 Lod = 0; Lod < 2; ++Lod) {
    Mesh->AddSourceModel();
    FMeshDescription Description;
    FStaticMeshAttributes Attributes(Description); Attributes.Register();
    const auto Group = Description.CreatePolygonGroup();
    Attributes.GetPolygonGroupMaterialSlotNames()[Group] = TEXT("Atlas");
    TArray<FVertexInstanceID> Corners;
    for (int32 K = 0; K < 3; ++K) {
      const auto V = Description.CreateVertex();
      Attributes.GetVertexPositions()[V] = FVector3f(K == 1, 0, K == 2);
      Corners.Add(Description.CreateVertexInstance(V));
    }
    Description.CreateTriangle(Group, Corners);
    Mesh->CreateMeshDescription(Lod, MoveTemp(Description));
    Mesh->CommitMeshDescription(Lod);
  }
  TestTrue(TEXT("Billboard slot assigned"), AssignPlantBillboardLodMaterial(Mesh, 1, Billboard));
  TestEqual(TEXT("Normal LOD stays on atlas"), Mesh->GetSectionInfoMap().Get(0, 0).MaterialIndex, 0);
  TestEqual(TEXT("Billboard gets separate slot"), Mesh->GetSectionInfoMap().Get(1, 0).MaterialIndex, 1);
  TestEqual(TEXT("Original section map agrees"), Mesh->GetOriginalSectionInfoMap().Get(1, 0).MaterialIndex, 1);
  TestEqual(TEXT("Source slot survives rebuild"), FStaticMeshAttributes(*Mesh->GetMeshDescription(1)).GetPolygonGroupMaterialSlotNames()[FPolygonGroupID(0)], Billboard->GetFName());
  TestTrue(TEXT("Reimport reuses Billboard MI"), Import(true) == Billboard);
  TestTrue(TEXT("Micro disables Shared"), HasSwitch(TEXT("SharedEnable"), false));
  TestTrue(TEXT("Micro disables interaction"), HasSwitch(TEXT("Interactive"), false));
  const auto ImportAtlasOpacity = [&](UTexture *SeparateMask, bool bDiffuseAlpha) {
    return CreatePlantMaterialInstance(Folder, TEXT("Probe"), AtlasTexture, nullptr, nullptr, SeparateMask, nullptr,
        TEXT("atlas"), false, false, EPlantSyntheticWind::None, ParentPath, true, 0.f, nullptr, {}, false, false, bDiffuseAlpha);
  };
  TestTrue(TEXT("独立遮罩重用同一实例"), ImportAtlasOpacity(BillboardTexture, false) == Atlas);
  TestTrue(TEXT("改用 Diffuse.A 后保持 Masked"), ImportAtlasOpacity(nullptr, true) == Atlas &&
      Atlas->BasePropertyOverrides.bOverride_BlendMode && Atlas->BasePropertyOverrides.BlendMode == BLEND_Masked);
  TestFalse(TEXT("合并后的材质释放旧遮罩"), Atlas->TextureParameterValues.ContainsByPredicate([&](const FTextureParameterValue &P) {
    return P.ParameterValue == BillboardTexture;
  }));
  TestTrue(TEXT("移除颜色透贴后恢复父材质混合模式"), ImportAtlasOpacity(nullptr, false) == Atlas &&
      !Atlas->BasePropertyOverrides.bOverride_BlendMode);
  ObjectTools::DeleteSingleObject(Atlas, false); ObjectTools::DeleteSingleObject(Billboard, false);
  ObjectTools::DeleteSingleObject(Parent, false); ObjectTools::DeleteSingleObject(BillboardParent, false);
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveBillboardProjectTest, "AssetHive.Plants.BillboardProjectImport",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveBillboardProjectTest::RunTest(const FString &Parameters) {
  FString File;
  if (!FParse::Value(FCommandLine::Get(), TEXT("AssetHiveBillboardValidationJob="), File)) {
    AddInfo(TEXT("Supply -AssetHiveBillboardValidationJob=<job> with project parents in a scratch project."));
    return true;
  }
  FString Json;
  TSharedPtr<FJsonObject> Job;
  if (!TestTrue(TEXT("Read Billboard fixture"), FFileHelper::LoadFileToString(Json, *File) &&
      FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Job))) return false;
  const auto &Assets = Job->GetArrayField(TEXT("assets"));
  const FString Root = TEXT("/Game/AssetHiveBillboardTest_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
  auto *Importer = NewObject<UAssetHiveImportCommandlet>();
  FGCObjectScopeGuard Guard(Importer);
  TArray<FString> Folders;
  auto &Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
  for (int32 Pass = 0; Pass < 2; ++Pass) {
    if (!TestEqual(TEXT("Import Billboard project job"), Importer->ImportJob(Job, Root, {}, &Folders), 0)) return false;
    if (GShaderCompilingManager) GShaderCompilingManager->FinishAllCompilation();
    TestEqual(TEXT("Every fixture imported"), Folders.Num(), Assets.Num());
    for (int32 Index = 0; Index < Folders.Num(); ++Index) {
      const auto Asset = Assets[Index]->AsObject();
      const FString Family = Asset->GetStringField(TEXT("billboardTestFamily"));
      const bool bStatic = Family == TEXT("Micro") || Family == TEXT("Foliage_ThirdParty");
      const bool bLod = Asset->GetStringField(TEXT("plantExportMode")) == TEXT("lod");
      TArray<FAssetData> Objects;
      Registry.GetAssetsByPath(FName(*Folders[Index]), Objects, true);
      int32 Meshes = 0;
      for (const auto &Object : Objects) {
        auto *Mesh = Cast<UStaticMesh>(Object.GetAsset());
        if (!Mesh) continue;
        ++Meshes;
        TestEqual(Family + TEXT(" source LOD count"), Mesh->GetNumSourceModels(), bLod ? 2 : 1);
        if (bLod) TestFalse(TEXT("Explicit FBX LOD uses conventional LOD rendering"), Mesh->GetNaniteSettings().bEnabled);
        int32 BillboardSlots = 0;
        UMaterialInstanceConstant *Atlas = nullptr, *Billboard = nullptr;
        for (const auto &Slot : Mesh->GetStaticMaterials()) {
          auto *MI = Cast<UMaterialInstanceConstant>(Slot.MaterialInterface);
          if (!MI || !MI->Parent) continue;
          if (MI->Parent->GetName().Contains(TEXT("_Billboard"))) { ++BillboardSlots; Billboard = MI; }
          else Atlas = MI;
          if (!GUsingNullRHI) {
            const auto *Resource = MI->GetMaterialResource(GMaxRHIShaderPlatform);
            TestTrue(MI->GetName() + TEXT(" compiled permutation"), Resource && Resource->GetGameThreadShaderMap() && Resource->GetCompileErrors().IsEmpty());
          }
        }
        TestEqual(Family + TEXT(" Billboard slot count after reimport"), BillboardSlots, bLod ? 1 : 0);
        if (!bLod) {
          TestEqual(TEXT("Nanite Masked has no stale slots"), Mesh->GetStaticMaterials().Num(), 1);
          TestTrue(TEXT("Fallback uses Nanite"), Mesh->GetNaniteSettings().bEnabled);
          TestTrue(TEXT("Fallback uses Masked"), Atlas && Atlas->GetBlendMode() == BLEND_Masked);
          continue;
        }
        if (!TestTrue(Family + TEXT(" dedicated materials"), Atlas && Billboard && Atlas != Billboard)) continue;
        TestEqual(Family + TEXT(" Billboard family"), Billboard->Parent->GetName(), TEXT("MI_Env_") + Family +
            (Family == TEXT("Foliage_ThirdParty") ? TEXT("_Billboard_VT") : TEXT("_Billboard_ST_VT")));
        const int32 BillboardSlot = Mesh->GetStaticMaterials().IndexOfByPredicate([&](const FStaticMaterial &Slot) { return Slot.MaterialInterface == Billboard; });
        const auto *RenderData = Mesh->GetRenderData();
        TestTrue(TEXT("Built Billboard render sections"), RenderData && RenderData->LODResources.Num() == 2);
        if (RenderData && RenderData->LODResources.Num() == 2) {
          for (const auto &Section : RenderData->LODResources[1].Sections) TestEqual(TEXT("Rendered Billboard uses its own MI"), Section.MaterialIndex, BillboardSlot);
          for (const auto &Section : RenderData->LODResources[0].Sections) TestNotEqual(TEXT("Rendered atlas does not use Billboard"), Section.MaterialIndex, BillboardSlot);
        }
        for (FName Name : {FName(TEXT("SharedEnable")), FName(TEXT("Branch1Enable")), FName(TEXT("Branch2Enable")), FName(TEXT("RippleEnable")), FName(TEXT("Interactive"))}) {
          bool Value = false; FGuid Id;
          Billboard->GetStaticSwitchParameterValue(FMaterialParameterInfo(Name), Value, Id);
          TestEqual(Family + TEXT(" ") + Name.ToString(), Value, !bStatic && Name == FName(TEXT("SharedEnable")));
        }
        if (Family == TEXT("Foliage_ThirdParty")) {
          for (const FName Name : {FName(TEXT("WindField MaxEffect Scale")), FName(TEXT("InteriWind_MaxWPO")),
              FName(TEXT("InterWind Rot Intensity")), FName(TEXT("InterWind Velocity Intensity"))}) {
            float Value = 1.f;
            TestTrue(Name.ToString() + TEXT(" disabled on static Billboard"), Billboard->GetScalarParameterValue(FMaterialParameterInfo(Name), Value) && Value == 0.f);
          }
          FLinearColor Value;
          TestTrue(TEXT("Legacy bend range disabled"), Billboard->GetVectorParameterValue(FMaterialParameterInfo(TEXT("WindBend Range")), Value) && Value == FLinearColor::Transparent);
        }
        UTexture *AtlasTexture = nullptr, *BillboardTexture = nullptr;
        bool bVT = false; FGuid Id;
        Billboard->GetStaticSwitchParameterValue(FMaterialParameterInfo(TEXT("Use VT")), bVT, Id);
        const FMaterialParameterInfo Diffuse{FName(bVT ? TEXT("Diffuse_VT") : TEXT("Diffuse"))};
        TestTrue(TEXT("Atlas and Billboard have distinct imported texture references"), Atlas->GetTextureParameterValue(Diffuse, AtlasTexture) &&
            Billboard->GetTextureParameterValue(Diffuse, BillboardTexture) && AtlasTexture && BillboardTexture && AtlasTexture != BillboardTexture);
      }
      TestEqual(Family + TEXT(" imported one mesh"), Meshes, 1);
    }
  }
  return true;
}

// Optional integration fixture: verify the ID at the import call sites, not only in name helpers.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveThirdPartyIdProjectTest, "AssetHive.Import.ThirdPartyIdProjectImport",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveThirdPartyIdProjectTest::RunTest(const FString &Parameters) {
  FString File;
  if (!FParse::Value(FCommandLine::Get(), TEXT("AssetHiveThirdPartyIdJob="), File)) {
    AddInfo(TEXT("Supply -AssetHiveThirdPartyIdJob=<job> in a scratch project with plant parents."));
    return true;
  }
  FString Json;
  TSharedPtr<FJsonObject> Job;
  if (!TestTrue(TEXT("Read desktop export job"), FFileHelper::LoadFileToString(Json, *File) &&
      FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Job))) return false;
  auto *Importer = NewObject<UAssetHiveImportCommandlet>();
  FGCObjectScopeGuard Guard(Importer);
  auto &Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
  const auto &Inputs = Job->GetArrayField(TEXT("assets"));
  TArray<FString> FirstPaths;
  for (int32 Pass = 0; Pass < 2; ++Pass) {
    TArray<FString> Folders, Paths;
    if (!TestEqual(TEXT("Import third-party batch"), Importer->ImportJob(Job, TEXT("/Game/AssetHiveIdTest"), {}, &Folders), 0) ||
        !TestEqual(TEXT("Every fixture imported"), Folders.Num(), Inputs.Num())) return false;
    for (int32 Index = 0; Index < Inputs.Num(); ++Index) {
      const auto Input = Inputs[Index]->AsObject();
      const FString Id = MakeSafeObjectName(Input->GetStringField(TEXT("id")));
      const FString Stem = TEXT("Env_Foliage_") + Id;
      TArray<FAssetData> Assets;
      Registry.GetAssetsByPath(FName(*Folders[Index]), Assets, true);
      int32 MeshCount = 0, MaterialCount = 0, TextureCount = 0;
      for (const auto &Asset : Assets) {
        UObject *Object = Asset.GetAsset();
        if (!TestNotNull(TEXT("Imported object"), Object)) continue;
        Paths.Add(Object->GetPathName());
        if (auto *Mesh = Cast<UStaticMesh>(Object)) {
          ++MeshCount;
          TestTrue(Mesh->GetName() + TEXT(" mesh ID"), Mesh->GetName().StartsWith(TEXT("SM_") + Stem + TEXT("_")));
          for (const auto &Slot : Mesh->GetStaticMaterials()) {
            auto *MI = Cast<UMaterialInstanceConstant>(Slot.MaterialInterface);
            TestTrue(Mesh->GetName() + TEXT(" material reference ID"), MI &&
                (MI->GetName() == TEXT("MI_") + Stem || MI->GetName().StartsWith(TEXT("MI_") + Stem + TEXT("_"))));
          }
        } else if (auto *MI = Cast<UMaterialInstanceConstant>(Object)) {
          ++MaterialCount;
          TestTrue(MI->GetName() + TEXT(" material ID"), MI->GetName() == TEXT("MI_") + Stem ||
              MI->GetName().StartsWith(TEXT("MI_") + Stem + TEXT("_")));
          TestTrue(MI->GetName() + TEXT(" texture overrides present"), MI->TextureParameterValues.Num() >= 4);
          for (const auto &Parameter : MI->TextureParameterValues) {
            TestTrue(MI->GetName() + TEXT(" texture reference ID"), Parameter.ParameterValue &&
                Parameter.ParameterValue->GetName().StartsWith(TEXT("T_") + Stem + TEXT("_")));
          }
        } else if (auto *Texture = Cast<UTexture>(Object)) {
          ++TextureCount;
          TestTrue(Texture->GetName() + TEXT(" texture ID"), Texture->GetName().StartsWith(TEXT("T_") + Stem + TEXT("_")));
        }
      }
      TestEqual(Id + TEXT(" mesh count"), MeshCount, Input->GetArrayField(TEXT("modelVariants")).Num());
      const int32 Groups = Input->GetArrayField(TEXT("materialGroups")).Num();
      TestEqual(Id + TEXT(" material count"), MaterialCount, Groups);
      TestEqual(Id + TEXT(" texture count"), TextureCount, Groups * 4);
      AddInfo(FString::Printf(TEXT("Pass %d %s: %d meshes, %d materials, %d textures"), Pass, *Id, MeshCount, MaterialCount, TextureCount));
    }
    Paths.Sort();
    if (Pass == 0) FirstPaths = Paths;
    else TestTrue(TEXT("Reimport reuses the same asset paths"), FirstPaths == Paths);
  }
  return true;
}

// Optional project integration fixture. Import normal Jobs, then inspect the actual mesh slots in memory.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveWindProjectImportTest, "AssetHive.Plants.SyntheticWindProjectImport",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveWindProjectImportTest::RunTest(const FString &Parameters) {
  FString File;
  if (!FParse::Value(FCommandLine::Get(), TEXT("AssetHiveWindValidationJob="), File)) {
    AddInfo(TEXT("Supply -AssetHiveWindValidationJob=<job> in a scratch project with the five Zion parents."));
    return true;
  }
  FString Json;
  TSharedPtr<FJsonObject> Job;
  if (!TestTrue(TEXT("Read project fixture"), FFileHelper::LoadFileToString(Json, *File) &&
      FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Job))) return false;
  const FString Root = TEXT("/Game/AssetHiveWindTest_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
  TArray<FString> Folders;
  UAssetHiveImportCommandlet *Importer = NewObject<UAssetHiveImportCommandlet>();
  FGCObjectScopeGuard Guard(Importer);
  if (!TestEqual(TEXT("Import Job"), Importer->ImportJob(Job, Root, {}, &Folders), 0)) return false;
  if (GShaderCompilingManager) GShaderCompilingManager->FinishAllCompilation();
  auto &Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
  TSet<FString> Masters;
  bool bCheckedOpaque = false;
  bool bCheckedMicro = false;
  TSet<bool> CheckedTextureBanks;
  // Each fixture entry has its own destination. Read expected asset-wide
  // capabilities from the job rather than assuming Ripple requires Branch2.
  const auto& Inputs = Job->GetArrayField(TEXT("assets"));
  if (!TestEqual(TEXT("One destination per fixture entry"), Folders.Num(), Inputs.Num())) return false;
  for (int32 Index = 0; Index < Inputs.Num(); ++Index) {
    const FString &Folder = Folders[Index];
    const TSharedPtr<FJsonObject>* Layers = nullptr;
    Inputs[Index]->AsObject()->TryGetObjectField(TEXT("plantWindLayers"), Layers);
    TArray<FAssetData> Assets;
    Registry.GetAssetsByPath(FName(*Folder), Assets, true);
    for (const auto &Asset : Assets) {
      if (Asset.AssetClassPath != UStaticMesh::StaticClass()->GetClassPathName()) continue;
      UStaticMesh *Mesh = Cast<UStaticMesh>(Asset.GetAsset());
      if (!TestNotNull(TEXT("Project mesh"), Mesh)) continue;
      for (const FStaticMaterial &Slot : Mesh->GetStaticMaterials()) {
        auto *MI = Cast<UMaterialInstanceConstant>(Slot.MaterialInterface);
        if (!TestNotNull(TEXT("Generated slot instance"), MI) || !TestNotNull(TEXT("Parent MI"), MI->Parent.Get())) continue;
        auto &Meta = PlantPackageMetadata(MI->GetOutermost()->GetMetaData());
        const FString Style = Meta.GetValue(MI, TEXT("AssetHiveSyntheticWind"));
        if (Mesh->GetPathName().Contains(TEXT("/Vegetation/Micro/"))) {
          bCheckedMicro = true;
          TestEqual(TEXT("Micro uses its project parent"), MI->Parent->GetPathName(),
              FString(TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_Micro_ST_VT.MI_Env_Micro_ST_VT")));
          TestTrue(TEXT("Micro has no generated wind preset"), Style.IsEmpty());
          for (const FName Param : {FName(TEXT("Diffuse")), FName(TEXT("Normal")), FName(TEXT("ORM")), FName(TEXT("SubsurfaceColor"))}) {
            TestTrue(Param.ToString() + TEXT(" micro texture in the ordinary sampler bank"),
                MI->TextureParameterValues.ContainsByPredicate([&](const FTextureParameterValue &P) {
                  return P.ParameterInfo.Name == Param && P.ParameterValue && !P.ParameterValue->VirtualTextureStreaming;
                }));
          }
          if (!GUsingNullRHI) {
            const FMaterialResource *Resource = MI->GetMaterialResource(GMaxRHIShaderPlatform);
            TestTrue(TEXT("Micro material compiles"), Resource && Resource->GetGameThreadShaderMap() && Resource->GetCompileErrors().IsEmpty());
          }
          continue;
        }
        if (ThirdPartyWindSubtype(ThirdPartyWindMode(Inputs[Index]->AsObject())).IsEmpty() && Style.IsEmpty()) {
          TestEqual(TEXT("Untargeted wind uses generic ThirdParty MI"), MI->Parent->GetPathName(),
                    FString(TEXT("/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_Foliage_ThirdParty_VT.MI_Env_Foliage_ThirdParty_VT")));
          continue;
        }
        const bool bTree = Style == TEXT("Tree");
        const bool bBush = Style.StartsWith(TEXT("Bush"));
        TestFalse(TEXT("Generated wind preset recorded"), Style.IsEmpty());
        float BoundsMode = 0.f;
        TestTrue(TEXT("Every synthetic plant family defaults to UV3 mode 2, including meshes without Branch2"),
            MI->GetScalarParameterValue(FMaterialParameterInfo(AssetHivePlantWind::ScalarUV3BoundsMode), BoundsMode)
            && BoundsMode == 2.f);
        const FString Name = Slot.ImportedMaterialSlotName.ToString();
        FString Base = bTree ? TEXT("M_Env_Tree_ST") : bBush ? TEXT("M_Env_Bush_ST") : TEXT("M_Env_Grass_ST");
        if (bTree && Name.EndsWith(TEXT("_Trunk"))) Base = TEXT("M_Env_Tree_TrunkBranch_ST");
        if (bTree && Name.EndsWith(TEXT("_TrunkTiling"))) Base = TEXT("M_Env_Tree_TrunkBranch_Tiling_ST");
        const FString Expected = TEXT("/Game/MaterialLibrary/Environment/Common/Foliage/Mat/") + Base + TEXT(".") + Base;
        TestEqual(Name + TEXT(" effective master"), MI->GetMaterial()->GetPathName(), Expected);
        Masters.Add(MI->GetMaterial()->GetName());
        if (!GUsingNullRHI) {
          const FMaterialResource *Resource = MI->GetMaterialResource(GMaxRHIShaderPlatform);
          TestTrue(Name + TEXT(" compiled material permutation"), Resource && Resource->GetGameThreadShaderMap() &&
              Resource->GetCompileErrors().IsEmpty());
        }
        UTexture *History = nullptr, *ParentHistory = nullptr;
        const FMaterialParameterInfo HistoryParam(TEXT("Wind Response History"));
        TestTrue(Name + TEXT(" uses project wind response history"),
            MI->GetTextureParameterValue(HistoryParam, History) && History &&
            MI->Parent->GetTextureParameterValue(HistoryParam, ParentHistory) && ParentHistory == History);
        bool bVirtual = false;
        FGuid VTId;
        TestTrue(Name + TEXT(" texture bank switch"), MI->GetStaticSwitchParameterValue(
            FMaterialParameterInfo(TEXT("Use VT")), bVirtual, VTId));
        CheckedTextureBanks.Add(bVirtual);
        const FName DiffuseName(bVirtual ? TEXT("Diffuse_VT") : TEXT("Diffuse"));
        TestTrue(Name + TEXT(" imported albedo matches the active sampler"), MI->TextureParameterValues.ContainsByPredicate(
            [&](const FTextureParameterValue &P) { return P.ParameterInfo.Name == DiffuseName && P.ParameterValue &&
                static_cast<bool>(P.ParameterValue->VirtualTextureStreaming) == bVirtual; }));
        bool bBranch2 = bTree || bBush || Style==TEXT("Palm") || Style==TEXT("Herb");
        bool bRipple = bBranch2;
        if (Layers && Layers->IsValid()) {
          (*Layers)->TryGetBoolField(TEXT("hasSecondary"), bBranch2);
          (*Layers)->TryGetBoolField(TEXT("hasTerminal"), bRipple);
        }
        for (const TPair<FName, bool> &Switch : TArray<TPair<FName, bool>>{
             {TEXT("Interactive"), true}, {TEXT("SharedEnable"), true}, {TEXT("Branch1Enable"), true},
             {TEXT("Branch2Enable"), bBranch2}, {TEXT("HasBranch2Data_Internal"), bBranch2},
             {TEXT("Use Remapped UV3"), bBranch2}, {TEXT("RippleEnable"), bRipple}}) {
          bool Value = false;
          FGuid Id;
          TestTrue(Name + TEXT(" ") + Switch.Key.ToString(), MI->GetStaticSwitchParameterValue(
              FMaterialParameterInfo(Switch.Key), Value, Id) && Value == Switch.Value);
        }
        if (Style == TEXT("Palm")) {
          float Speed = 0.f, Bend = 0.f;
          TestTrue(Name + TEXT(" frond tip clock advances"), MI->GetScalarParameterValue(FMaterialParameterInfo(TEXT("RippleSpeed")), Speed) && Speed > 0.f);
          TestTrue(Name + TEXT(" Tree frond bending enabled"), MI->GetScalarParameterValue(FMaterialParameterInfo(TEXT("Branch1Bend")), Bend) && Bend > 0.f);
        }
        for (const FName Param : {FName(TEXT("WindField Layer Speed Response")), FName(TEXT("Wind Normal Velocity Fix")),
                                  FName(TEXT("Wind Motion Low Frequency")), FName(TEXT("Wind Motion Max Frequency"))}) {
          float Actual = 0.f, Parent = 0.f;
          TestTrue(Name + TEXT(" inherits ") + Param.ToString(),
              MI->GetScalarParameterValue(FMaterialParameterInfo(Param), Actual) &&
              MI->Parent->GetScalarParameterValue(FMaterialParameterInfo(Param), Parent) && Actual == Parent &&
              !MI->ScalarParameterValues.ContainsByPredicate([&](const FScalarParameterValue &P) { return P.ParameterInfo.Name == Param; }));
        }
        auto *Desc = Mesh->GetMeshDescription(0);
        TestTrue(Name + TEXT(" packed UVs"), Desc && Mesh->GetSourceModel(0).BuildSettings.bUseFullPrecisionUVs &&
            FStaticMeshAttributes(*Desc).GetVertexInstanceUVs().GetNumChannels() >= (bBranch2 ? 4 : 3));
        if (Mesh->GetPathName().Contains(TEXT("/OPAQUE/")) || Mesh->GetName().Contains(TEXT("OPAQUE"))) {
          bCheckedOpaque = true;
          TestEqual(Name + TEXT(" cutout blend mode"), MI->GetBlendMode(), BLEND_Opaque);
        }
        AddInfo(FString::Printf(TEXT("%s / %s / %s -> %s"), *Mesh->GetName(), *Name, *Style, *Base));
      }
    }
  }
  if (FParse::Param(FCommandLine::Get(), TEXT("AssetHiveWindExpectMicro"))) {
    TestTrue(TEXT("Static Micro imported alongside the wind presets"), bCheckedMicro);
  }
  TestEqual(TEXT("All five project masters covered"), Masters.Num(), 5);
  TestTrue(TEXT("Opaque cutout variant covered"), bCheckedOpaque);
  if (FParse::Param(FCommandLine::Get(), TEXT("AssetHiveWindExpectBothTextureBanks"))) {
    TestEqual(TEXT("Ordinary and VT samplers covered"), CheckedTextureBanks.Num(), 2);
  }
  return true;
}

// Optional local fixtures named grass.fbx, grass_LOD1.fbx, etc. Run in a scratch project.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveWindFbxSamplesTest, "AssetHive.Plants.SyntheticWindFbxSamples",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveWindFbxSamplesTest::RunTest(const FString &Parameters) {
  FString Directory;
  if (!FParse::Value(FCommandLine::Get(), TEXT("AssetHiveWindFixtures="), Directory)) {
    AddInfo(TEXT("Supply -AssetHiveWindFixtures=<directory> to test authored FBX pairs."));
    return true;
  }
  FAssetToolsModule &AssetTools = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools");
  const TPair<const TCHAR *, EPlantSyntheticWind> Cases[] = {
      {TEXT("grass"), EPlantSyntheticWind::Branch1}, {TEXT("bush"), EPlantSyntheticWind::Branch1Branch2UV3},
      {TEXT("fern"), EPlantSyntheticWind::Fern}, {TEXT("herb"), EPlantSyntheticWind::Herb},
      {TEXT("groundcover"), EPlantSyntheticWind::GroundCover}, {TEXT("palm"), EPlantSyntheticWind::Palm},
      {TEXT("tree"), EPlantSyntheticWind::Tree}};
  const FString Folder = TEXT("/Game/AssetHiveWindTest_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
  for (const auto &Entry : Cases) {
    const FString Name(Entry.Key);
    UStaticMesh *Mesh = ImportStaticMeshAsset(AssetTools, Directory / (Name + TEXT(".fbx")), Folder, Name, false);
    if (!TestNotNull(Name + TEXT(" imported"), Mesh)) continue;
    FPlantModelLodEntry Lod;
    Lod.SourceFile = Directory / (Name + TEXT("_LOD1.fbx"));
    Lod.LodIndex = 1;
    TestEqual(Name + TEXT(" custom LOD"), ImportPlantCustomLods(AssetTools, Mesh, {Lod}, Folder, Name), 1);
    TArray<TArray<FVector2f>> OriginalUV0;
    for (int32 Index = 0; Index < Mesh->GetNumSourceModels(); ++Index) {
      auto &Original = OriginalUV0.AddDefaulted_GetRef();
      FMeshDescription *Description = Mesh->GetMeshDescription(Index);
      if (!TestNotNull(Name + TEXT(" source LOD"), Description)) continue;
      const auto UVs = FStaticMeshAttributes(*Description).GetVertexInstanceUVs();
      for (const auto Id : Description->VertexInstances().GetElementIDs()) Original.Add(UVs.Get(Id, 0));
    }
    FString Summary;
    TestTrue(Name + TEXT(" baked"), ApplySyntheticSpeedTreeWind(Mesh, Entry.Value, nullptr, Summary));
    for (int32 Index = 0; Index < OriginalUV0.Num(); ++Index) {
      if (OriginalUV0[Index].IsEmpty()) continue;
      FMeshDescription *Description = Mesh->GetMeshDescription(Index);
      const auto UVs = FStaticMeshAttributes(*Description).GetVertexInstanceUVs();
      const bool bBush = HasSyntheticBranch2(Entry.Value);
      if (!TestTrue(Name + TEXT(" channels"), UVs.GetNumChannels() >= (bBush ? 4 : 3))) continue;
      float Min = 1.f, Max = 0.f, RippleMax = 0.f, ChildMax = 0.f, LayerDifference = 0.f;
      bool bValid = true;
      int32 Vertex = 0;
      for (const auto Id : Description->VertexInstances().GetElementIDs()) {
        const auto Weights = UVs.Get(Id, 2);
        bValid &= UVs.Get(Id, 0) == OriginalUV0[Index][Vertex++] && !UVs.Get(Id, 1).ContainsNaN()
            && FMath::IsWithinInclusive(Weights.X, 0.f, 1.f) && FMath::IsWithinInclusive(Weights.Y, 0.f, 1.f);
        Min = FMath::Min(Min, Weights.X);
        Max = FMath::Max(Max, Weights.X);
        RippleMax = FMath::Max(RippleMax, Weights.Y);
        if (bBush) {
          const auto Packed = UVs.Get(Id, 3);
          const int32 RippleCode = AssetHivePlantWind::RippleNibble(Packed.X, 1)
              + 16 * AssetHivePlantWind::RippleNibble(Packed.Y, 0);
          bValid &= !Packed.ContainsNaN() && RippleCode == FMath::RoundToInt(Weights.Y * 255.f);
          const float Child = (AssetHivePlantWind::UV3Word(Packed.X) % 256) / 255.f;
          ChildMax = FMath::Max(ChildMax, Child);
          LayerDifference = FMath::Max(LayerDifference, FMath::Abs(Child - Weights.X));
        }
      }
      AddInfo(FString::Printf(TEXT("%s LOD%d: %d corners, B1 %.3f..%.3f, B2 max %.3f, ripple max %.3f"),
                             *Name, Index, Vertex, Min, Max, ChildMax, RippleMax));
      TestTrue(Name + TEXT(" UV0 and packed weights"), bValid);
      TestTrue(Name + TEXT(" root and tip motion"), Min < 0.1f && Max > 0.25f);
      TestTrue(Name + TEXT(" independent child motion"), !bBush || (ChildMax > 0.15f && LayerDifference > 0.15f));
      TestTrue(Name + TEXT(" palm tip ripple"), Entry.Value != EPlantSyntheticWind::Palm || RippleMax > 0.1f);
      TestTrue(Name + TEXT(" full precision"), Mesh->GetSourceModel(Index).BuildSettings.bUseFullPrecisionUVs);
    }
    ObjectTools::DeleteSingleObject(Mesh, false);
  }
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetHiveMissingSmoothingGroupsTest,
    "AssetHive.Import.MissingSmoothingGroups",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAssetHiveMissingSmoothingGroupsTest::RunTest(const FString &Parameters) {
  UStaticMesh *Mesh = NewObject<UStaticMesh>(
      GetTransientPackage(), FName(TEXT("AssetHiveSmoothingProbe")), RF_Transient);
  FGCObjectScopeGuard MeshGuard(Mesh);
  Mesh->AddSourceModel();

  FMeshDescription Description;
  FStaticMeshAttributes Attributes(Description);
  Attributes.Register();
  TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
  TVertexInstanceAttributesRef<FVector3f> Normals =
      Attributes.GetVertexInstanceNormals();
  const FPolygonGroupID Group = Description.CreatePolygonGroup();
  Attributes.GetPolygonGroupMaterialSlotNames()[Group] =
      FName(TEXT("Material_0"));

  auto AddCorner = [&Description, &Positions, &Normals](
                       const FVector3f &Position, const FVector3f &Normal) {
    const FVertexID Vertex = Description.CreateVertex();
    Positions[Vertex] = Position;
    const FVertexInstanceID Instance = Description.CreateVertexInstance(Vertex);
    Normals[Instance] = Normal;
    return Instance;
  };

  const FVertexInstanceID A = AddCorner(FVector3f(0.0f, 0.0f, 0.0f),
                                        FVector3f(0.0f, 0.0f, 1.0f));
  const FVertexInstanceID B = AddCorner(FVector3f(1.0f, 0.0f, 0.0f),
                                        FVector3f(0.0f, 0.0f, 1.0f));
  const FVertexInstanceID C = AddCorner(FVector3f(0.0f, 1.0f, 0.0f),
                                        FVector3f(0.0f, 0.0f, 1.0f));
  const FVertexInstanceID D = AddCorner(FVector3f(0.0f, 0.0f, 1.0f),
                                        FVector3f(0.0f, 1.0f, 0.0f));
  const FVertexInstanceID E = AddCorner(FVector3f(1.0f, 1.0f, 0.0f),
                                        FVector3f(0.0f, 0.0f, 1.0f));
  Description.CreateTriangle(Group, {A, B, C});
  Description.CreateTriangle(Group, {B, A, D});
  Description.CreateTriangle(Group, {A, E, C});
  Mesh->CreateMeshDescription(0, MoveTemp(Description));
  Mesh->CommitMeshDescription(0);

  FString Summary;
  TestTrue(TEXT("Missing smoothing groups are generated"),
           ApplyGeneratedSmoothingGroups(Mesh, 60.0f, Summary));
  TestFalse(TEXT("Recompute Normals remains disabled"),
            Mesh->GetSourceModel(0).BuildSettings.bRecomputeNormals);

  FMeshDescription *Generated = Mesh->GetMeshDescription(0);
  if (!TestNotNull(TEXT("Generated mesh description exists"), Generated)) {
    return false;
  }
  FStaticMeshAttributes GeneratedAttributes(*Generated);
  TEdgeAttributesRef<bool> EdgeHardnesses =
      GeneratedAttributes.GetEdgeHardnesses();
  int32 HardEdgeCount = 0;
  for (const FEdgeID EdgeID : Generated->Edges().GetElementIDs()) {
    HardEdgeCount += EdgeHardnesses[EdgeID] ? 1 : 0;
  }
  TestEqual(TEXT("Fixture edge count"), Generated->Edges().Num(), 7);
  TestEqual(TEXT("Right-angle and border edges are hard"), HardEdgeCount, 6);
  TestTrue(TEXT("Summary records the disabled normal recompute"),
           Summary.Contains(TEXT("Recompute Normals remains disabled")));
  return true;
}

#endif
