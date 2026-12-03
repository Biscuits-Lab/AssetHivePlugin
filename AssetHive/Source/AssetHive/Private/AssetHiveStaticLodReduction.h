#pragma once

#include "MeshDescription.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshOperations.h"
#include "OverlappingCorners.h"
#include "IMeshReductionInterfaces.h"
#include "IMeshReductionManagerModule.h"
#include "AssetHiveLodQuality.h"

namespace AssetHiveStaticLodReduction
{
inline TArray<AssetHiveLodQuality::FPart> Describe(const FMeshDescription& Mesh, TArray<FTriangleID>* TriangleIds = nullptr)
{
    TArray<FVector3f> Positions;
    Positions.SetNum(Mesh.Vertices().GetArraySize());
    const auto VertexPositions = FStaticMeshConstAttributes(Mesh).GetVertexPositions();
    for (FVertexID V : Mesh.Vertices().GetElementIDs()) Positions[V.GetValue()] = VertexPositions[V];
    TArray<uint32> Indices;
    for (FTriangleID T : Mesh.Triangles().GetElementIDs()) {
        if (TriangleIds) TriangleIds->Add(T);
        for (FVertexID V : Mesh.GetTriangleVertices(T)) Indices.Add(V.GetValue());
    }
    return AssetHiveLodQuality::Describe(Positions, Indices);
}

inline FMeshDescription Extract(const FMeshDescription& Source, const TSet<FPolygonID>& Keep, FElementIDRemappings* OutRemap = nullptr)
{
    FMeshDescription Result(Source);
    TArray<FPolygonID> Remove;
    for (FPolygonID P : Result.Polygons().GetElementIDs()) if (!Keep.Contains(P)) Remove.Add(P);
    Result.DeletePolygons(Remove);
    FElementIDRemappings Remap;
    Result.Compact(Remap);
    if (OutRemap) *OutRemap = MoveTemp(Remap);
    return Result;
}

struct FPiecePolygons { int32 Index; TSet<FPolygonID> Polygons; };

// Partition before extracting individual pieces: copying the entire character
// for every chain link grows as faces * pieces. Each level now copies at most
// twice the remaining geometry, while retaining all registered attributes.
inline void VisitPieces(const FMeshDescription& Source, const TArray<FPiecePolygons>& Groups,
    TFunctionRef<void(const FMeshDescription&, int32)> Visit, int64* CopiedPolygons = nullptr)
{
    if (Groups.IsEmpty()) return;
    if (Groups.Num() == 1) {
        if (CopiedPolygons) *CopiedPolygons += Source.Polygons().Num();
        Visit(Extract(Source, Groups[0].Polygons), Groups[0].Index);
        return;
    }
    const int32 Mid = Groups.Num() / 2;
    for (int32 Side = 0; Side < 2; ++Side) {
        const int32 Start = Side == 0 ? 0 : Mid, End = Side == 0 ? Mid : Groups.Num();
        TSet<FPolygonID> Keep;
        for (int32 I = Start; I < End; ++I) Keep.Append(Groups[I].Polygons);
        FElementIDRemappings Remap;
        if (CopiedPolygons) *CopiedPolygons += Source.Polygons().Num();
        const FMeshDescription Half = Extract(Source, Keep, &Remap);
        TArray<FPiecePolygons> Children;
        for (int32 I = Start; I < End; ++I) {
            FPiecePolygons Child; Child.Index = Groups[I].Index;
            for (FPolygonID P : Groups[I].Polygons) Child.Polygons.Add(Remap.GetRemappedPolygonID(P));
            Children.Add(MoveTemp(Child));
        }
        VisitPieces(Half, Children, Visit, CopiedPolygons);
    }
}

// Reduce connected pieces independently. A chain link that cannot be safely
// simplified must not force the entire garment back to the artist source.
inline bool Reduce(const FMeshDescription& Source, float Ratio, FMeshDescription& Result)
{
    auto& Manager = FModuleManager::LoadModuleChecked<IMeshReductionManagerModule>(TEXT("MeshReductionInterface"));
    IMeshReduction* Reducer = Manager.GetStaticMeshReductionInterface();
    if (!Reducer) return false;
    TArray<FTriangleID> TriangleIds;
    const double Started = FPlatformTime::Seconds();
    const auto Parts = Describe(Source, &TriangleIds);
    if (Parts.IsEmpty()) return false;
    FStaticMeshAttributes(Result).Register();
    FStaticMeshOperations::FAppendSettings Append;
    for (bool& MergeUV : Append.bMergeUVChannels) MergeUV = true;
    TSet<FPolygonID> Protected;
    TArray<FPiecePolygons> Groups;
    for (int32 Index = 0; Index < Parts.Num(); ++Index) {
        const auto& Part = Parts[Index];
        TSet<FPolygonID> Polygons;
        for (int32 Offset : Part.TriangleOffsets) Polygons.Add(Source.GetTrianglePolygon(TriangleIds[Offset]));
        // Small pieces are inexpensive and disproportionately important to the
        // silhouette. Keep their exact source attributes, including all UVs.
        if (Part.Faces <= 8) { Protected.Append(Polygons); continue; }
        Groups.Add({Index, MoveTemp(Polygons)});
    }
    if (!Protected.IsEmpty()) Groups.Add({INDEX_NONE, MoveTemp(Protected)});
    UE_LOG(LogTemp, Display, TEXT("AssetHive LOD: %.2f, %d triangles, %d pieces; extraction/reduction started"), Ratio, Source.Triangles().Num(), Groups.Num());
    int32 Completed = 0;
    VisitPieces(Source, Groups, [&](const FMeshDescription& Piece, int32 Index) {
        if (Index == INDEX_NONE) { FStaticMeshOperations::AppendMeshDescription(Piece, Result, Append); return; }
        const auto& Part = Parts[Index];
        const auto Original = Describe(Piece);
        FOverlappingCorners Overlaps;
        FStaticMeshOperations::FindOverlappingCorners(Overlaps, Piece, 0.f);
        bool bAccepted = false;
        // A shared ladder makes successive LOD candidate sets nested, avoiding
        // a coarser level becoming heavier just because its retry steps differ.
        for (float Keep : {.02f, .1f, .15f, .4f, .5f, .65f, .8f, .9f, .95f}) {
            if (Keep < Ratio) continue;
            FMeshReductionSettings Settings;
            Settings.PercentTriangles = Keep;
            Settings.WeldingThreshold = 0.f;
            Settings.SilhouetteImportance = EMeshFeatureImportance::Highest;
            Settings.TextureImportance = Ratio >= .4f ? EMeshFeatureImportance::Highest : EMeshFeatureImportance::Normal;
            Settings.ShadingImportance = EMeshFeatureImportance::High;
            FMeshDescription Reduced;
            FStaticMeshAttributes(Reduced).Register();
            float Deviation = 0.f;
            Reducer->ReduceMeshDescription(Reduced, Deviation, Piece, Overlaps, Settings);
            const double Limit = FMath::Max(.0001, Part.Bounds.GetSize().Length() * AssetHiveLodQuality::SurfaceTolerance(Ratio));
            if (FMath::IsFinite(Deviation) && Deviation <= Limit
                && AssetHiveLodQuality::PreservesStructure(Original, Describe(Reduced), AssetHiveLodQuality::BoundsTolerance(Ratio))) {
                FStaticMeshOperations::AppendMeshDescription(Reduced, Result, Append);
                bAccepted = true; break;
            }
        }
        if (!bAccepted) FStaticMeshOperations::AppendMeshDescription(Piece, Result, Append);
        if (++Completed % 32 == 0) UE_LOG(LogTemp, Display, TEXT("AssetHive LOD: %d/%d pieces, %.1fs"), Completed, Groups.Num(), FPlatformTime::Seconds() - Started);
    });
    const bool bValid = AssetHiveLodQuality::PreservesStructure(Parts, Describe(Result), AssetHiveLodQuality::BoundsTolerance(Ratio));
    UE_LOG(LogTemp, Display, TEXT("AssetHive LOD: %.2f finished in %.1fs, %d triangles, structure %s"), Ratio, FPlatformTime::Seconds() - Started, Result.Triangles().Num(), bValid ? TEXT("ok") : TEXT("failed"));
    return bValid;
}
}
