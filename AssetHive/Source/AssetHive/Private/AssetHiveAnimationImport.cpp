#include "AssetHiveAnimationImport.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimBoneCompressionSettings.h"
#include "Animation/AnimCurveCompressionSettings.h"
#include "AnimationUtils.h"
#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "Editor.h"
#include "ContentBrowserModule.h"
#include "ISourceControlModule.h"
#include "ISourceControlProvider.h"
#include "SourceControlOperations.h"
#include "IContentBrowserSingleton.h"
#include "AssetImportTask.h"
#include "AssetToolsModule.h"
#include "IAssetTools.h"
#include "Factories/FbxImportUI.h"
#include "Factories/FbxAnimSequenceImportData.h"
#include "Factories/FbxFactory.h"
#include "Factories/ReimportFbxAnimSequenceFactory.h"
#include "HAL/FileManager.h"
#include "Framework/Application/SlateApplication.h"
#include "Misc/CoreDelegates.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopedCVar.h"
#include "Misc/SecureHash.h"
#include "Runtime/Launch/Resources/Version.h"
#include "UObject/Package.h"
#include "UObject/MetaData.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"

namespace
{
    bool Flag(const TSharedRef<FJsonObject>& Json, const TCHAR* Name, bool Default)
    {
        bool Value = Default;
        Json->TryGetBoolField(Name, Value);
        return Value;
    }

    bool GamePath(const FString& Path)
    {
        return Path.StartsWith(TEXT("/Game/")) && FPackageName::IsValidLongPackageName(Path)
            && !Path.Contains(TEXT(".."));
    }

    struct FBatchDialogState
    {
        bool bHasConfirmedDialog = false;
        bool bCanceledByUser = false;
        TStrongObjectPtr<UFbxImportUI> ConfirmedOptions;
        TStrongObjectPtr<UFbxAnimSequenceImportData> ConfirmedAnimData;
        TMap<FString, USkeleton*> ConfirmedSkeletonByRequestedPath;
        TArray<TStrongObjectPtr<USkeleton>> SkeletonGuards;
    };

    void CaptureConfirmedBatchSettings(
        FBatchDialogState& State,
        const FString& RequestedSkeletonKey,
        UFbxImportUI* EffectiveUI,
        UAnimSequence* Animation)
    {
        if (EffectiveUI)
        {
            State.ConfirmedOptions.Reset(DuplicateObject<UFbxImportUI>(EffectiveUI, GetTransientPackage()));
        }
        UFbxAnimSequenceImportData* SourceAnimData = Animation
            ? Cast<UFbxAnimSequenceImportData>(Animation->AssetImportData)
            : nullptr;
        if (!SourceAnimData && EffectiveUI)
        {
            SourceAnimData = EffectiveUI->AnimSequenceImportData;
        }
        if (SourceAnimData)
        {
            UFbxAnimSequenceImportData* SavedData = DuplicateObject<UFbxAnimSequenceImportData>(SourceAnimData, GetTransientPackage());
            SavedData->SourceData.SourceFiles.Reset();
            State.ConfirmedAnimData.Reset(SavedData);
        }
        if (Animation)
        {
            if (USkeleton* ActualSkeleton = Animation->GetSkeleton())
            {
                State.SkeletonGuards.Emplace(ActualSkeleton);
                State.ConfirmedSkeletonByRequestedPath.Add(RequestedSkeletonKey, ActualSkeleton);
            }
        }
        State.bHasConfirmedDialog = true;
    }

    TSharedRef<FJsonObject> ImportOne(const TSharedRef<FJsonObject>& Entry, bool bValidateOnly = false, FBatchDialogState* BatchState = nullptr)
    {
        auto Result = MakeShared<FJsonObject>();
        FString Key, Name, Source, Target, SkeletonPath, PreviewMeshPath, Kind;
        Entry->TryGetStringField(TEXT("key"), Key);
        Entry->TryGetStringField(TEXT("name"), Name);
        Entry->TryGetStringField(TEXT("kind"), Kind);
        Entry->TryGetStringField(TEXT("sourcePath"), Source);
        Entry->TryGetStringField(TEXT("targetPath"), Target);
        Entry->TryGetStringField(TEXT("skeletonPath"), SkeletonPath);
        Entry->TryGetStringField(TEXT("previewMeshPath"), PreviewMeshPath);
        const bool bPreviewMeshAuto = Flag(Entry, TEXT("previewMeshAuto"), false);
        Result->SetStringField(TEXT("key"), Key);
        Result->SetStringField(TEXT("path"), Target);
        const auto Fail = [&Result](const FString& Message)
        {
            Result->SetStringField(TEXT("status"), TEXT("failed"));
            Result->SetStringField(TEXT("message"), Message);
            return Result;
        };
        if (Key.IsEmpty() || Kind != TEXT("animSequence") || !GamePath(Target)
            || FPackageName::GetLongPackageAssetName(Target) != Name || (!SkeletonPath.IsEmpty() && !GamePath(SkeletonPath))
            || (!PreviewMeshPath.IsEmpty() && !GamePath(PreviewMeshPath)))
            return Fail(TEXT("动画名称、目标路径、Skeleton 或 Preview Skeletal Mesh 路径不合法"));
        if (!Source.EndsWith(TEXT(".fbx"), ESearchCase::IgnoreCase) || !FPaths::FileExists(Source))
            return Fail(TEXT("动画 FBX 文件不存在：") + Source);
        const TSharedPtr<FJsonObject>* ConfigPtr = nullptr;
        if (!Entry->TryGetObjectField(TEXT("config"), ConfigPtr) || !ConfigPtr || !ConfigPtr->IsValid())
            return Fail(TEXT("缺少动画导入设置"));
        const auto Config = ConfigPtr->ToSharedRef();
        double Version = 0, SampleRate = 0;
        FString Length, Overwrite;
        Config->TryGetNumberField(TEXT("version"), Version);
        Config->TryGetNumberField(TEXT("sampleRate"), SampleRate);
        Config->TryGetStringField(TEXT("animationLength"), Length);
        Config->TryGetStringField(TEXT("overwrite"), Overwrite);
        if (Version != 1 || Flag(Config, TEXT("importMesh"), true) || !Flag(Config, TEXT("importAnimations"), false)
            || Flag(Config, TEXT("importMaterials"), true) || Flag(Config, TEXT("importTextures"), true)
            || SampleRate != 60 || Length != TEXT("exportedTime") || Overwrite != TEXT("reimport"))
            return Fail(TEXT("不支持的动画导入设置，请更新 AssetHive"));
        const bool bShowDialog = Flag(Config, TEXT("showImportDialog"), true) && !IsRunningCommandlet();
        const bool bRequirePreviewMesh = Flag(Config, TEXT("requirePreviewMesh"), false);
        const FString RequestedSkeletonKey = !SkeletonPath.IsEmpty()
            ? SkeletonPath.ToLower()
            : (!PreviewMeshPath.IsEmpty() ? (TEXT("preview:") + PreviewMeshPath.ToLower()) : FString());
        USkeletalMesh* PreviewMesh = nullptr;
        if (!PreviewMeshPath.IsEmpty())
        {
            const FString PreviewMeshObjectPath = PreviewMeshPath + TEXT(".") + FPackageName::GetLongPackageAssetName(PreviewMeshPath);
            PreviewMesh = LoadObject<USkeletalMesh>(nullptr, *PreviewMeshObjectPath, nullptr, LOAD_NoWarn | LOAD_Quiet);
            if (!PreviewMesh)
            {
                PreviewMesh = LoadObject<USkeletalMesh>(nullptr, *PreviewMeshPath, nullptr, LOAD_NoWarn | LOAD_Quiet);
            }
            if (!PreviewMesh) return Fail(TEXT("Preview Skeletal Mesh 不存在或不是骨骼网格：") + PreviewMeshPath);
            if (!PreviewMesh->GetSkeleton()) return Fail(TEXT("Preview Skeletal Mesh 缺少关联骨架：") + PreviewMeshPath);
        }
        USkeleton* Skeleton = nullptr;
        if (!bValidateOnly && BatchState)
        {
            if (USkeleton* const* ConfirmedSkeleton = BatchState->ConfirmedSkeletonByRequestedPath.Find(RequestedSkeletonKey))
            {
                Skeleton = *ConfirmedSkeleton;
            }
        }
        if (!Skeleton && !SkeletonPath.IsEmpty())
        {
            Skeleton = LoadObject<USkeleton>(nullptr, *SkeletonPath, nullptr, LOAD_NoWarn | LOAD_Quiet);
            if (!Skeleton) return Fail(TEXT("Skeleton 不存在：") + SkeletonPath);
        }
        const FString ObjectPath = Target + TEXT(".") + Name;
        const FString TargetFilename = FPackageName::LongPackageNameToFilename(Target, FPackageName::GetAssetPackageExtension());
        if (IFileManager::Get().FileExists(*TargetFilename) && IFileManager::Get().IsReadOnly(*TargetFilename))
            return Fail(TEXT("目标资产为只读，请先在 P4 中迁出后重试：") + Target);
        UObject* ExistingObject = LoadObject<UObject>(nullptr, *ObjectPath, nullptr, LOAD_NoWarn | LOAD_Quiet);
        if (!ExistingObject && IFileManager::Get().FileExists(*TargetFilename))
            return Fail(TEXT("目标文件存在但无法读取，未覆盖：") + Target);
        UAnimSequence* Existing = Cast<UAnimSequence>(ExistingObject);
        if (ExistingObject && !Existing) return Fail(TEXT("目标位置已有非动画资产，未覆盖"));
        if (Existing && Existing->GetOutermost()->IsDirty())
            return Fail(TEXT("目标动画有未保存修改，请先在 UE 中处理后重试：") + Target);
        if (Existing && !Skeleton) Skeleton = Existing->GetSkeleton();
        if (!Skeleton && PreviewMesh && PreviewMesh->GetSkeleton()) Skeleton = PreviewMesh->GetSkeleton();
        if (!Skeleton && !bShowDialog) return Fail(TEXT("Skeleton 不存在：") + SkeletonPath);
        if (Existing && Existing->GetSkeleton() != Skeleton)
            return Fail(TEXT("已有动画使用不同 Skeleton，请选择原 Skeleton 或更换目标目录"));
        if (!Existing && bRequirePreviewMesh && !PreviewMesh)
            return Fail(TEXT("新增动画必须指定有效的 Preview Skeletal Mesh，请先在 AssetHive 发送窗口填写"));
        if (PreviewMesh && Skeleton)
        {
            USkeleton* MeshSkeleton = PreviewMesh->GetSkeleton();
            if (!MeshSkeleton || !MeshSkeleton->IsCompatibleForEditor(Skeleton))
                return Fail(TEXT("Preview Skeletal Mesh 与目标 Skeleton 不兼容，请重新选择：") + PreviewMeshPath);
        }

        UAnimBoneCompressionSettings* BoneSettings = Existing ? Existing->BoneCompressionSettings.Get() : FAnimationUtils::GetDefaultAnimationBoneCompressionSettings();
        UAnimCurveCompressionSettings* CurveSettings = Existing ? Existing->CurveCompressionSettings.Get() : FAnimationUtils::GetDefaultAnimationCurveCompressionSettings();
        bool bCompressionFallback = false;
        if (!BoneSettings || !BoneSettings->AreSettingsValid())
        {
            if (!Flag(Config, TEXT("allowEngineCompressionFallback"), false))
                return Fail(TEXT("骨骼压缩设置没有可用编码器，未导入；可启用“本次动画使用 UE 默认压缩”，或修复工程压缩设置"));
            BoneSettings = LoadObject<UAnimBoneCompressionSettings>(nullptr, TEXT("/Engine/Animation/DefaultAnimBoneCompressionSettings.DefaultAnimBoneCompressionSettings"));
            bCompressionFallback = true;
        }
        if (!CurveSettings || !CurveSettings->AreSettingsValid())
        {
            if (!Flag(Config, TEXT("allowEngineCompressionFallback"), false))
                return Fail(TEXT("曲线压缩设置不可用，未导入；请检查工程压缩设置"));
            CurveSettings = LoadObject<UAnimCurveCompressionSettings>(nullptr, TEXT("/Engine/Animation/DefaultAnimCurveCompressionSettings.DefaultAnimCurveCompressionSettings"));
            bCompressionFallback = true;
        }
        if (!BoneSettings || !BoneSettings->AreSettingsValid() || !CurveSettings || !CurveSettings->AreSettingsValid())
            return Fail(TEXT("UE 默认压缩设置也不可用，未导入，请检查引擎内容"));
        const TSharedPtr<FJsonObject>* Provenance = nullptr;
        FString ExpectedProvenanceMd5;
        FString ExpectedRegistrationId;
        const bool bHasProvenance = Entry->TryGetObjectField(TEXT("animationProvenance"), Provenance) && Provenance && Provenance->IsValid();
        if (bHasProvenance)
        {
            (*Provenance)->TryGetStringField(TEXT("sourceMd5"), ExpectedProvenanceMd5);
            (*Provenance)->TryGetStringField(TEXT("registrationId"), ExpectedRegistrationId);
            if (ExpectedProvenanceMd5.Len() != 32 || ExpectedRegistrationId.IsEmpty())
                return Fail(TEXT("Hive 动画来源记录格式无效，请重新归档后发送"));
            if (!ExpectedProvenanceMd5.Equals(LexToString(FMD5Hash::HashFile(*Source)), ESearchCase::IgnoreCase))
                return Fail(TEXT("Hive 归档后 FBX 已改变，请重新归档后发送"));
        }
        if (bValidateOnly)
        {
            Result->SetStringField(TEXT("status"), TEXT("ready"));
            return Result;
        }

        const bool bReuseBatchOptions = BatchState && BatchState->bHasConfirmedDialog;
        const bool bPromptThisItem = AssetHiveAnimationImport::ShouldPromptForBatchEntry(
            bShowDialog, bReuseBatchOptions, Existing != nullptr, Skeleton != nullptr);
        TStrongObjectPtr<UFbxImportUI> Options(
            bReuseBatchOptions && BatchState->ConfirmedOptions.IsValid()
                ? DuplicateObject<UFbxImportUI>(BatchState->ConfirmedOptions.Get(), GetTransientPackage())
                : NewObject<UFbxImportUI>());
        Options->bAutomatedImportShouldDetectType = false;
        Options->MeshTypeToImport = FBXIT_Animation;
        Options->OriginalImportType = FBXIT_Animation;
        Options->bImportAsSkeletal = true;
        Options->bImportMesh = false;
        Options->bImportAnimations = true;
        Options->bImportMaterials = false;
        Options->bImportTextures = false;
        Options->Skeleton = Skeleton;
        Options->OverrideAnimationName = Name;
        if (bReuseBatchOptions && BatchState->ConfirmedAnimData.IsValid())
        {
            Options->AnimSequenceImportData = DuplicateObject<UFbxAnimSequenceImportData>(BatchState->ConfirmedAnimData.Get(), Options.Get());
            Options->AnimSequenceImportData->SourceData.SourceFiles.Reset();
        }
        else
        {
            UFbxAnimSequenceImportData* Data = Options->AnimSequenceImportData;
            Data->AnimationLength = FBXALIT_ExportedTime;
            Data->bUseDefaultSampleRate = false;
            Data->CustomSampleRate = 60;
            Data->bImportBoneTracks = Flag(Config, TEXT("importBoneTracks"), true);
            Data->bImportCustomAttribute = Flag(Config, TEXT("importCustomAttribute"), true);
            Data->bRemoveRedundantKeys = Flag(Config, TEXT("removeRedundantKeys"), false);
            Data->bConvertScene = Flag(Config, TEXT("convertScene"), true);
            Data->bForceFrontXAxis = false;
        }

        TStrongObjectPtr<UAssetImportTask> Task(NewObject<UAssetImportTask>());
        Task->Filename = Source;
        Task->DestinationPath = FPackageName::GetLongPackagePath(Target);
        Task->DestinationName = Name;
        Task->Options = Options.Get();
        Task->bAutomated = !bPromptThisItem;
        Task->bReplaceExisting = true;
        Task->bReplaceExistingSettings = true;
        Task->bSave = false;
        // Configure only this import's new sequence before the FBX controller
        // queues compression. A broken project default must not run first.
        TStrongObjectPtr<UAnimBoneCompressionSettings> BoneGuard(BoneSettings);
        TStrongObjectPtr<UAnimCurveCompressionSettings> CurveGuard(CurveSettings);
        const auto ConstructedHandle = FCoreUObjectDelegates::OnObjectConstructed.AddLambda(
            [ObjectPath, BoneSettings, CurveSettings](UObject* Object)
            {
                if (IsInGameThread())
                    if (auto* Sequence = Cast<UAnimSequence>(Object); Sequence && Sequence->GetPathName() == ObjectPath)
                    {
                        Sequence->BoneCompressionSettings = BoneSettings;
                        Sequence->CurveCompressionSettings = CurveSettings;
                    }
            });
        ON_SCOPE_EXIT { FCoreUObjectDelegates::OnObjectConstructed.Remove(ConstructedHandle); };
        UAnimSequence* Animation = nullptr;
        {
            // Keep animation imports on the legacy FBX factory so UFbxImportUI
            // (including the pre-selected Skeleton and confirmed batch options)
            // is honored consistently even when Interchange FBX is enabled.
            FScopedCVar<int32> LegacyFbx(TEXT("Interchange.FeatureFlags.Import.FBX"), 0);
            if (Existing)
            {
                // Use the native animation reimporter and its result, rather than
                // assuming success because the existing object can still be loaded.
                TStrongObjectPtr<UReimportFbxAnimSequenceFactory> Factory(NewObject<UReimportFbxAnimSequenceFactory>());
                Factory->AssetImportTask = Task.Get();
                Factory->ImportUI = Options.Get();
                Factory->SetAutomatedReimport(!bPromptThisItem);
                Factory->SetForceShowDialog(bPromptThisItem);
                auto* OldData = UFbxAnimSequenceImportData::GetImportDataForAnimSequence(Existing, nullptr);
                const FString PreviousSource = OldData ? OldData->GetFirstFilename() : FString();
                UAssetImportData* PreviousImportData = Existing->AssetImportData;
                TStrongObjectPtr<UAssetImportData> PreviousImportDataGuard(PreviousImportData);
                auto* PreviousBoneSettings = Existing->BoneCompressionSettings.Get();
                auto* PreviousCurveSettings = Existing->CurveCompressionSettings.Get();
                Existing->WaitOnExistingCompression();
                Existing->BoneCompressionSettings = BoneSettings;
                Existing->CurveCompressionSettings = CurveSettings;
                if (bReuseBatchOptions && BatchState->ConfirmedAnimData.IsValid())
                {
                    auto* UpdatedData = DuplicateObject<UFbxAnimSequenceImportData>(BatchState->ConfirmedAnimData.Get(), Existing);
                    if (PreviousImportData)
                    {
                        UpdatedData->SourceData = PreviousImportData->SourceData;
                    }
                    Existing->AssetImportData = UpdatedData;
                }
                Factory->SetReimportPaths(Existing, {Source});
                const auto Status = Factory->Reimport(Existing);
                if (Status == EReimportResult::Succeeded && BatchState && bPromptThisItem)
                {
                    UFbxImportUI* EffectiveUI = Factory->ImportUI;
                    if (!EffectiveUI) EffectiveUI = Options.Get();
                    CaptureConfirmedBatchSettings(*BatchState, RequestedSkeletonKey, EffectiveUI, Existing);
                }
                Factory->CleanUp();
                if (Status != EReimportResult::Succeeded)
                {
                    Existing->AssetImportData = PreviousImportData;
                    if (PreviousImportData)
                    {
                        Factory->SetReimportPaths(Existing, {PreviousSource});
                    }
                    Existing->BoneCompressionSettings = PreviousBoneSettings;
                    Existing->CurveCompressionSettings = PreviousCurveSettings;
                    if (BatchState && bPromptThisItem) BatchState->bCanceledByUser = true;
                    return Fail(TEXT("动画重新导入失败或已取消，请查看 UE Output Log"));
                }
                Animation = Existing;
            }
            else
            {
                TStrongObjectPtr<UFbxFactory> Factory(NewObject<UFbxFactory>());
                Factory->ImportUI = Options.Get();
                Factory->SetDetectImportTypeOnImport(false);
                if (bPromptThisItem)
                {
                    Factory->EnableShowOption();
                }
                // UFbxFactory::FactoryCreateFile resets FFbxImporter::ImportOptions before calling
                // GetImportOptions(), which then overwrites ImportUI->Skeleton with NULL (or a
                // folder-scanned skeleton) before opening SFbxOptionWindow. Restore the user's
                // selected Skeleton once right before the modal FBX Import Options window is shown.
                bool bRestoredModalSkeleton = false;
                FDelegateHandle ModalSkeletonHandle;
                if (bPromptThisItem && Skeleton)
                {
#if ENGINE_MAJOR_VERSION > 5 || (ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 8)
                    ModalSkeletonHandle = FCoreDelegates::PreSlateModalWithContext.AddLambda(
                        [&bRestoredModalSkeleton, OptionsPtr = Options.Get(), Skeleton](const FCoreDelegates::FModalWindowContext& Context)
                        {
                            if (!bRestoredModalSkeleton && !Context.bIsSlowTaskWindow.Get(false) && IsInGameThread())
                            {
                                bRestoredModalSkeleton = true;
                                OptionsPtr->Skeleton = Skeleton;
                            }
                        });
#else
                    if (FSlateApplication::IsInitialized())
                    {
                        ModalSkeletonHandle = FSlateApplication::Get().GetOnModalLoopTickEvent().AddLambda(
                            [&bRestoredModalSkeleton, OptionsPtr = Options.Get(), Skeleton](float)
                            {
                                if (!bRestoredModalSkeleton && IsInGameThread())
                                {
                                    bRestoredModalSkeleton = true;
                                    OptionsPtr->Skeleton = Skeleton;
                                }
                            });
                    }
#endif
                }
                ON_SCOPE_EXIT
                {
                    if (ModalSkeletonHandle.IsValid())
                    {
#if ENGINE_MAJOR_VERSION > 5 || (ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 8)
                        FCoreDelegates::PreSlateModalWithContext.Remove(ModalSkeletonHandle);
#else
                        if (FSlateApplication::IsInitialized())
                        {
                            FSlateApplication::Get().GetOnModalLoopTickEvent().Remove(ModalSkeletonHandle);
                        }
#endif
                    }
                };
                Task->Factory = Factory.Get();
                FModuleManager::LoadModuleChecked<FAssetToolsModule>(TEXT("AssetTools")).Get().ImportAssetTasks({Task.Get()});
                for (UObject* Object : Task->GetObjects())
                    if (auto* Imported = Cast<UAnimSequence>(Object); Imported && Imported->GetPathName() == ObjectPath)
                        Animation = Imported;
                if (Animation && BatchState && bPromptThisItem)
                {
                    CaptureConfirmedBatchSettings(*BatchState, RequestedSkeletonKey, Options.Get(), Animation);
                }
                Factory->CleanUp();
                if (!Animation)
                {
                    if (BatchState && bPromptThisItem) BatchState->bCanceledByUser = true;
                    return Fail(TEXT("动画导入失败或已取消，请查看 UE Output Log"));
                }
            }
        }
        // Wait before replacing settings used by the factory's async compression.
        Animation->WaitOnExistingCompression();
        USkeletalMesh* TargetPreviewMesh = nullptr;
        if (Existing && Existing->GetPreviewMesh() && bPreviewMeshAuto)
        {
            TargetPreviewMesh = Existing->GetPreviewMesh();
        }
        else if (PreviewMesh)
        {
            TargetPreviewMesh = PreviewMesh;
        }
        if (TargetPreviewMesh)
        {
            USkeleton* ActualSkeleton = Animation->GetSkeleton();
            USkeleton* MeshSkeleton = TargetPreviewMesh->GetSkeleton();
            if (!ActualSkeleton || !MeshSkeleton || !MeshSkeleton->IsCompatibleForEditor(ActualSkeleton))
                return Fail(TEXT("Preview Skeletal Mesh 与导入后的骨架不兼容，未保存：") + TargetPreviewMesh->GetOutermost()->GetName());
            Animation->SetPreviewMesh(TargetPreviewMesh, /*bMarkAsDirty=*/false);
            if (!Existing)
            {
                // 仅首次新增导入时用 Preview Skeletal Mesh 初始化 RetargetSourceAsset，避免重导覆盖已有设置
                Animation->SetRetargetSourceAsset(TargetPreviewMesh);
                Animation->UpdateRetargetSourceAssetData();
            }
        }
        else if (!Existing && bRequirePreviewMesh)
        {
            return Fail(TEXT("新增动画必须指定有效的 Preview Skeletal Mesh，未保存"));
        }
        Animation->BoneCompressionSettings = BoneSettings;
        Animation->CurveCompressionSettings = CurveSettings;
        Animation->bEnableRootMotion = Flag(Config, TEXT("enableRootMotion"), true);
        Animation->bForceRootLock = Flag(Config, TEXT("forceRootLock"), true);
        Animation->PostEditChange();
        Animation->WaitOnExistingCompression();
        if (!Animation->IsCompressedDataValid())
            return Fail(TEXT("动画已读取，但 UE 动画压缩失败；请检查目标工程的动画压缩设置和 Output Log"));
        Animation->MarkPackageDirty();
        UPackage* Package = Animation->GetOutermost();
        if (bHasProvenance)
        {
            const bool bImportedHashMatches = Animation->AssetImportData
                && Animation->AssetImportData->GetSourceData().SourceFiles.Num() == 1
                && LexToString(Animation->AssetImportData->GetSourceData().SourceFiles[0].FileHash).Equals(ExpectedProvenanceMd5, ESearchCase::IgnoreCase);
            if (!bImportedHashMatches || !ExpectedProvenanceMd5.Equals(LexToString(FMD5Hash::HashFile(*Source)), ESearchCase::IgnoreCase))
                return Fail(TEXT("UE 实际导入的 FBX 指纹与 Hive 归档版本不一致，请重新归档后发送"));
            FString Serialized;
            FJsonSerializer::Serialize(Provenance->ToSharedRef(), TJsonWriterFactory<>::Create(&Serialized));
            Package->GetMetaData().SetValue(Animation, TEXT("AssetHive.AnimationProvenance"), *Serialized);
            Result->SetStringField(TEXT("animationRegistrationId"), ExpectedRegistrationId);
        }
        else
        {
            // 旧客户端可继续导入，但不能继承已有资产的有效来源资格。
            Package->GetMetaData().RemoveValue(Animation, TEXT("AssetHive.AnimationProvenance"));
        }
        const FString Filename = FPackageName::LongPackageNameToFilename(Package->GetName(), FPackageName::GetAssetPackageExtension());
        IFileManager::Get().MakeDirectory(*FPaths::GetPath(Filename), true);
        FSavePackageArgs SaveArgs;
        SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
        SaveArgs.SaveFlags = SAVE_NoError;
        if (!UPackage::SavePackage(Package, Animation, *Filename, SaveArgs))
            return Fail(TEXT("动画已导入但保存失败，请在 UE 中检查并保存：") + Target);
        if (!IFileManager::Get().FileExists(*Filename))
            return Fail(TEXT("动画保存后未找到文件：") + Filename);
        Result->SetStringField(TEXT("status"), TEXT("success"));
        Result->SetStringField(TEXT("action"), Existing ? TEXT("reimported") : TEXT("added"));
        Result->SetStringField(TEXT("path"), Animation->GetPathName());
        Result->SetStringField(TEXT("savedFilename"), Filename);
        Result->SetStringField(TEXT("savedHash"), LexToString(FMD5Hash::HashFile(*Filename)));
        if (Animation->AssetImportData && !Animation->AssetImportData->GetSourceData().SourceFiles.IsEmpty())
            Result->SetStringField(TEXT("sourceHash"), LexToString(Animation->AssetImportData->GetSourceData().SourceFiles[0].FileHash));
        Result->SetStringField(TEXT("boneCompressionPath"), BoneSettings->GetPathName());
        Result->SetStringField(TEXT("message"), bCompressionFallback
            ? TEXT("已保存；本次动画使用 UE 默认压缩，工程配置未修改") : TEXT("已保存"));
        if (Animation->GetSkeleton())
            Result->SetStringField(TEXT("skeletonPath"), Animation->GetSkeleton()->GetOutermost()->GetName());
        if (USkeletalMesh* SavedPreviewMesh = Animation->GetPreviewMesh())
            Result->SetStringField(TEXT("previewMeshPath"), SavedPreviewMesh->GetOutermost()->GetName());
        return Result;
    }
}

bool AssetHiveAnimationImport::ShouldPromptForBatchEntry(bool bShowDialog, bool bHasConfirmedDialog, bool bHasExistingAnimation, bool bHasResolvedSkeleton)
{
    return bShowDialog && (!bHasConfirmedDialog || (!bHasExistingAnimation && !bHasResolvedSkeleton));
}

TSharedRef<FJsonObject> AssetHiveAnimationImport::Run(const TSharedRef<FJsonObject>& Job, TFunction<void(int32, const FString&)> Progress)
{
    check(IsInGameThread());
    auto Result = MakeShared<FJsonObject>();
    Result->SetArrayField(TEXT("entries"), {});
    double Version = 0;
    Job->TryGetNumberField(TEXT("version"), Version);
    const TArray<TSharedPtr<FJsonValue>>* Animations = nullptr;
    if (Version != 1 || !Job->TryGetArrayField(TEXT("animations"), Animations) || !Animations || Animations->IsEmpty())
    {
        Result->SetStringField(TEXT("error"), TEXT("无效的动画导入任务"));
        return Result;
    }
    TArray<TSharedPtr<FJsonValue>> Entries;
    TSet<FString> Targets, Keys;
    // Validate the entire batch before any import, so an invalid/duplicate
    // later entry cannot leave earlier successes without a result receipt.
    for (const auto& Value : *Animations)
    {
        const auto Entry = Value.IsValid() && Value->Type == EJson::Object ? Value->AsObject() : nullptr;
        FString Target, Key;
        if (!Entry.IsValid() || !Entry->TryGetStringField(TEXT("targetPath"), Target)
            || !Entry->TryGetStringField(TEXT("key"), Key) || Key.IsEmpty()
            || Targets.Contains(Target.ToLower()) || Keys.Contains(Key))
        {
            Result->SetStringField(TEXT("error"), TEXT("动画任务包含无效条目或重复的目标/标识"));
            return Result;
        }
        Targets.Add(Target.ToLower());
        Keys.Add(Key);
    }
    if (Flag(Job, TEXT("inspectOnly"), false))
    {
        for (const auto& Value : *Animations)
        {
            const auto Entry = Value->AsObject();
            auto Row = MakeShared<FJsonObject>();
            const FString Target = Entry->GetStringField(TEXT("targetPath"));
            Row->SetStringField(TEXT("key"), Entry->GetStringField(TEXT("key")));
            if (!GamePath(Target))
            {
                Row->SetStringField(TEXT("error"), TEXT("UE 目标路径不合法"));
            }
            else
            {
                const FString Filename = FPackageName::LongPackageNameToFilename(Target, FPackageName::GetAssetPackageExtension());
                const bool bExists = IFileManager::Get().FileExists(*Filename);
                Row->SetBoolField(TEXT("exists"), bExists);
                UPackage* LoadedPackage = FindPackage(nullptr, *Target);
                Row->SetBoolField(TEXT("dirty"), LoadedPackage && LoadedPackage->IsDirty());
                if (bExists)
                {
                    const auto Hash = FMD5Hash::HashFile(*Filename);
                    if (!Hash.IsValid()) Row->SetStringField(TEXT("error"), TEXT("UE 资产文件无法读取"));
                    else Row->SetStringField(TEXT("savedHash"), LexToString(Hash));
                }
            }
            Entries.Add(MakeShared<FJsonValueObject>(Row));
        }
        Result->SetArrayField(TEXT("entries"), Entries);
        return Result;
    }
    if (GEditor && !IsRunningCommandlet() && ISourceControlModule::Get().IsEnabled())
    {
        TArray<FString> ExistingFiles;
        for (const auto& Value : *Animations)
        {
            const FString Target = Value->AsObject()->GetStringField(TEXT("targetPath"));
            FString Filename;
            if (GamePath(Target) && FPackageName::DoesPackageExist(Target, &Filename))
                ExistingFiles.Add(FPaths::ConvertRelativePathToFull(Filename));
        }
        if (!ExistingFiles.IsEmpty())
        {
            // AssetHive checks out these packages with the workspace's p4 client.
            // Refresh the editor's cached state for the same files.
            ISourceControlModule::Get().GetProvider().Execute(ISourceControlOperation::Create<FUpdateStatus>(), ExistingFiles, EConcurrency::Asynchronous);
        }
    }
    bool bPreflightFailed = false;
    for (const auto& Value : *Animations)
    {
        const auto Row = ImportOne(Value->AsObject().ToSharedRef(), true);
        bPreflightFailed |= Row->GetStringField(TEXT("status")) == TEXT("failed");
        Entries.Add(MakeShared<FJsonValueObject>(Row));
    }
    if (bPreflightFailed)
    {
        for (const auto& Value : Entries)
        {
            const auto Row = Value->AsObject();
            if (Row->GetStringField(TEXT("status")) == TEXT("ready"))
            {
                Row->SetStringField(TEXT("status"), TEXT("skipped"));
                Row->SetStringField(TEXT("message"), TEXT("本批次检查未通过，未导入任何动画"));
            }
        }
        Result->SetArrayField(TEXT("entries"), Entries);
        return Result;
    }
    Entries.Reset();
    FBatchDialogState BatchState;
    for (int32 Index = 0; Index < Animations->Num(); ++Index)
    {
        const auto Entry = (*Animations)[Index]->AsObject();
        if (BatchState.bCanceledByUser)
        {
            auto Skipped = MakeShared<FJsonObject>();
            FString Key, Target;
            Entry->TryGetStringField(TEXT("key"), Key);
            Entry->TryGetStringField(TEXT("targetPath"), Target);
            Skipped->SetStringField(TEXT("key"), Key);
            Skipped->SetStringField(TEXT("path"), Target);
            Skipped->SetStringField(TEXT("status"), TEXT("skipped"));
            Skipped->SetStringField(TEXT("message"), TEXT("已在导入窗口取消，未导入后续动画"));
            Entries.Add(MakeShared<FJsonValueObject>(Skipped));
            continue;
        }
        FString Name;
        Entry->TryGetStringField(TEXT("name"), Name);
        Progress(FMath::RoundToInt(Index * 100.0 / Animations->Num()), TEXT("正在导入动画：") + Name);
        const auto Row = ImportOne(Entry.ToSharedRef(), false, &BatchState);
        Entries.Add(MakeShared<FJsonValueObject>(Row));
    }
    if (GEditor && !IsRunningCommandlet())
    {
        TArray<UObject*> SavedAnimations;
        for (const auto& Value : Entries)
        {
            const auto Row = Value->AsObject();
            if (Row->GetStringField(TEXT("status")) != TEXT("success")) continue;
            if (UAnimSequence* Animation = LoadObject<UAnimSequence>(nullptr, *Row->GetStringField(TEXT("path"))))
                SavedAnimations.Add(Animation);
        }
        // 在所有原生导入窗口关闭后统一选中，仅包含实际保存成功的动画。
        if (!SavedAnimations.IsEmpty())
        {
            FContentBrowserModule& ContentBrowser = FModuleManager::LoadModuleChecked<FContentBrowserModule>(TEXT("ContentBrowser"));
            ContentBrowser.Get().SyncBrowserToAssets(SavedAnimations, true, true);
        }
    }
    Result->SetArrayField(TEXT("entries"), Entries);
    return Result;
}
