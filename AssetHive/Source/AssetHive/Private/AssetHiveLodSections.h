#pragma once

#include "Engine/StaticMesh.h"
#include "StaticMeshAttributes.h"

namespace AssetHiveLodSections
{
struct FBinding { FMeshSectionInfo Current, Original; };

inline bool Same(const FMeshSectionInfo& A, const FMeshSectionInfo& B)
{
    return A.MaterialIndex == B.MaterialIndex && A.bEnableCollision == B.bEnableCollision
        && A.bCastShadow == B.bCastShadow && A.bVisibleInRayTracing == B.bVisibleInRayTracing
        && A.bAffectDistanceFieldLighting == B.bAffectDistanceFieldLighting && A.bForceOpaque == B.bForceOpaque;
}

// Polygon-group order belongs to each imported LOD, not to the LOD0 slot array.
// Carry the source LOD's actual section overrides by name, including its flags.
inline bool Resolve(const UStaticMesh& Mesh, int32 Base, const FMeshDescription& Generated, TArray<FBinding>& Bindings)
{
    const FMeshDescription* Source = Mesh.GetMeshDescription(Base);
    if (!Source) return false;
    TMap<FName, FBinding> ByName;
    const auto SourceNames = FStaticMeshConstAttributes(*Source).GetPolygonGroupMaterialSlotNames();
    int32 Section = 0;
    for (FPolygonGroupID Group : Source->PolygonGroups().GetElementIDs()) {
        if (!Source->GetNumPolygonGroupPolygons(Group)) continue;
        const auto Current = Mesh.GetSectionInfoMap().Get(Base, Section);
        const auto Original = Mesh.GetOriginalSectionInfoMap().IsValidSection(Base, Section)
            ? Mesh.GetOriginalSectionInfoMap().Get(Base, Section) : Current;
        if (!Mesh.GetStaticMaterials().IsValidIndex(Current.MaterialIndex)
            || !Mesh.GetStaticMaterials().IsValidIndex(Original.MaterialIndex)
            || ByName.Contains(SourceNames[Group])) return false;
        ByName.Add(SourceNames[Group], {Current, Original});
        ++Section;
    }
    const auto Names = FStaticMeshConstAttributes(Generated).GetPolygonGroupMaterialSlotNames();
    for (FPolygonGroupID Group : Generated.PolygonGroups().GetElementIDs()) {
        if (!Generated.GetNumPolygonGroupPolygons(Group)) continue;
        const auto* Binding = ByName.Find(Names[Group]);
        if (!Binding) return false;
        Bindings.Add(*Binding);
    }
    return !Bindings.IsEmpty();
}

inline bool Apply(UStaticMesh& Mesh, int32 Base, int32 Lod, const FMeshDescription& Generated)
{
    TArray<FBinding> Bindings;
    if (!Resolve(Mesh, Base, Generated, Bindings)) return false;
    for (int32 Section = Mesh.GetSectionInfoMap().GetSectionNumber(Lod) - 1; Section >= 0; --Section)
        Mesh.GetSectionInfoMap().Remove(Lod, Section);
    for (int32 Section = Mesh.GetOriginalSectionInfoMap().GetSectionNumber(Lod) - 1; Section >= 0; --Section)
        Mesh.GetOriginalSectionInfoMap().Remove(Lod, Section);
    for (int32 Section = 0; Section < Bindings.Num(); ++Section) {
        Mesh.GetSectionInfoMap().Set(Lod, Section, Bindings[Section].Current);
        Mesh.GetOriginalSectionInfoMap().Set(Lod, Section, Bindings[Section].Original);
    }
    return true;
}

inline bool Matches(const UStaticMesh& Mesh, int32 Base, int32 Lod)
{
    const FMeshDescription* Generated = Mesh.GetMeshDescription(Lod);
    if (!Generated) return false;
    TArray<FBinding> Bindings;
    if (!Resolve(Mesh, Base, *Generated, Bindings)) return false;
    for (int32 Section = 0; Section < Bindings.Num(); ++Section) {
        if (!Mesh.GetSectionInfoMap().IsValidSection(Lod, Section)
            || !Same(Mesh.GetSectionInfoMap().Get(Lod, Section), Bindings[Section].Current)
            || !Mesh.GetOriginalSectionInfoMap().IsValidSection(Lod, Section)
            || !Same(Mesh.GetOriginalSectionInfoMap().Get(Lod, Section), Bindings[Section].Original)) return false;
    }
    return Mesh.GetSectionInfoMap().GetSectionNumber(Lod) == Bindings.Num()
        && Mesh.GetOriginalSectionInfoMap().GetSectionNumber(Lod) == Bindings.Num();
}
}
