#include "MeshDescription.h"
#include "SkeletalMeshAttributes.h"
#include "Misc/ScopeExit.h"

THIRD_PARTY_INCLUDES_START
#include <fbxsdk.h>
THIRD_PARTY_INCLUDES_END

namespace AssetHiveCloth
{
struct FPoint
{
    FVector3f Position;
    FName Block;
};

static FIntVector Cell(FVector3f P)
{
    return FIntVector(FMath::FloorToInt(P.X / 2), FMath::FloorToInt(P.Y / 2), FMath::FloorToInt(P.Z / 2));
}

using FGrid = TMap<FIntVector, TArray<FPoint>>;

// Read the marked FBX as data only. Do not run a second skeletal import, assign
// materials, edit the skeleton or replace the model's actual import source.
static bool ReadPoints(const FString& File, TMap<FName, FGrid>& Out)
{
    FbxManager* Manager = FbxManager::Create();
    if (!Manager) return false;
    ON_SCOPE_EXIT { Manager->Destroy(); };
    auto* Options = FbxIOSettings::Create(Manager, IOSROOT);
    Options->SetBoolProp(IMP_FBX_EXTRACT_EMBEDDED_DATA, false);
    Manager->SetIOSettings(Options);
    auto* Reader = FbxImporter::Create(Manager, "");
    auto* Scene = FbxScene::Create(Manager, "");
    if (!Reader->Initialize(TCHAR_TO_UTF8(*File), -1, Options) || !Reader->Import(Scene)) return false;
    FbxAxisSystem Axis(FbxAxisSystem::eZAxis, static_cast<FbxAxisSystem::EFrontVector>(-FbxAxisSystem::eParityOdd), FbxAxisSystem::eRightHanded);
    Axis.ConvertScene(Scene);
    for (int32 Index = 0; Index < Scene->GetNodeCount(); ++Index)
    {
        auto* Node = Scene->GetNode(Index);
        auto* Mesh = Node->GetMesh();
        if (!Mesh) continue;
        auto Property = Node->FindProperty("zionClothPointsV1");
        if (!Property.IsValid() || Node->GetMaterialCount() != 1 || !Node->GetMaterial(0)) return false;
        const FName Slot(UTF8_TO_TCHAR(Node->GetMaterial(0)->GetName()));
        FString Text(UTF8_TO_TCHAR(Property.Get<FbxString>().Buffer()));
        TArray<FString> Fields;
        Text.ParseIntoArray(Fields, TEXT(";"), false);
        int32 Count, Faces;
        uint32 CRC;
        if (Fields.Num() < 4 || !LexTryParseString(Count, *Fields[0]) || Count != Mesh->GetControlPointsCount()
            || !LexTryParseString(Faces, *Fields[1]) || Faces != Mesh->GetPolygonCount() || Faces <= 0
            || !LexTryParseString(CRC, *Fields[2])) return false;
        TArray<FName> Labels;
        for (int32 Run = 3; Run < Fields.Num(); ++Run)
        {
            FString Length, Block;
            int32 Size;
            if (!Fields[Run].Split(TEXT(":"), &Length, &Block) || !LexTryParseString(Size, *Length)
                || Size <= 0 || Size > Count - Labels.Num() || Block.Len() >= NAME_SIZE || FName(*Block).IsNone()) return false;
            FName Label(*Block);
            for (int32 J = 0; J < Size; ++J) Labels.Add(Label);
        }
        if (Labels.Num() != Count) return false;
        TArray<FIntVector> Triangles;
        TBitArray<> Used(false, Count);
        for (int32 Face = 0; Face < Faces; ++Face)
        {
            if (Mesh->GetPolygonSize(Face) != 3) return false;
            int32 A = Mesh->GetPolygonVertex(Face, 0), B = Mesh->GetPolygonVertex(Face, 1), C = Mesh->GetPolygonVertex(Face, 2);
            if (A > B) Swap(A, B);
            if (B > C) Swap(B, C);
            if (A > B) Swap(A, B);
            if (A < 0 || C >= Count || Labels[A] != Labels[B] || Labels[A] != Labels[C]) return false;
            Triangles.Emplace(A, B, C);
            Used[A] = true;
            Used[B] = true;
            Used[C] = true;
        }
        Triangles.Sort([](const FIntVector& A, const FIntVector& B)
        {
            return A.X != B.X ? A.X < B.X : A.Y != B.Y ? A.Y < B.Y : A.Z < B.Z;
        });
        if (FCrc::MemCrc32(Triangles.GetData(), Faces * sizeof(FIntVector)) != CRC) return false;
        auto& Grid = Out.FindOrAdd(Slot);
        const FbxAMatrix Global = Node->EvaluateGlobalTransform();
        for (int32 I = 0; I < Count; ++I)
        {
            if (!Used[I]) continue;
            const auto P = Global.MultT(Mesh->GetControlPointAt(I));
            FVector3f Position(P[0], -P[1], P[2]);
            if (Position.ContainsNaN()) return false;
            Grid.FindOrAdd(Cell(Position)).Add({Position, Labels[I]});
        }
    }
    return !Out.IsEmpty();
}

static FName Nearest(const FGrid& Grid, const FVector3f& Position)
{
    // Coordinates are in cm. A distant or ambiguous match cannot authorize a bind.
    const FIntVector Home = Cell(Position);
    float Best = 4.f;
    FName Choice;
    for (int32 X = -1; X <= 1; ++X)
    for (int32 Y = -1; Y <= 1; ++Y)
    for (int32 Z = -1; Z <= 1; ++Z)
    {
        auto* Candidates = Grid.Find(Home + FIntVector(X, Y, Z));
        if (!Candidates) continue;
        for (const FPoint& Point : *Candidates)
        {
            const float D = FVector3f::DistSquared(Point.Position, Position);
            if (D < Best)
            {
                Best = D;
                Choice = Point.Block;
            }
            else if (D == Best && Point.Block != Choice) Choice = NAME_None;
        }
    }
    return Choice;
}

// A project source block covers whole connected triangles. Vote per component
// within a material, so retessellation cannot move isolated points to a nearby
// ornament. Duplicate unused control points must have an unambiguous twin.
FString RecoverPoints(const FString& File, const FMeshDescription& Desc, TArray<FName>& Out)
{
    TMap<FName, FGrid> Grids;
    if (!ReadPoints(File, Grids)) return TEXT("请补充同名且带 zionClothPointsV1 的项目导出 SK FBX");
    const FSkeletalMeshConstAttributes Attributes(Desc);
    auto Positions = Attributes.GetVertexPositions();
    auto Slots = Attributes.GetPolygonGroupMaterialSlotNames();
    const int32 N = Desc.Vertices().GetArraySize();
    TArray<int32> Parent;
    TArray<const FGrid*> Source;
    Source.Init(nullptr, N);
    for (int32 I = 0; I < N; ++I) Parent.Add(I);
    auto Root = [&Parent](int32 V)
    {
        while (V != Parent[V])
        {
            Parent[V] = Parent[Parent[V]];
            V = Parent[V];
        }
        return V;
    };
    for (auto Tri : Desc.Triangles().GetElementIDs())
    {
        const FName Slot = Slots[Desc.GetTrianglePolygonGroup(Tri)];
        auto* Grid = Grids.Find(Slot);
        if (!Grid) return TEXT("配套 FBX 材质不匹配 · ") + Slot.ToString();
        const auto Vertices = Desc.GetTriangleVertices(Tri);
        const int32 First = Root(Vertices[0].GetValue());
        for (auto Vertex : Vertices)
        {
            int32 V = Vertex.GetValue();
            if (Source[V] && Source[V] != Grid) return TEXT("多个材质共享源点，无法确定布料分区");
            Source[V] = Grid;
            Parent[Root(V)] = First;
        }
    }
    struct FVote
    {
        TMap<FName, int32> Counts;
        int32 Total = 0;
        FName Winner;
    };
    TMap<int32, FVote> Votes;
    for (auto Vertex : Desc.Vertices().GetElementIDs())
    {
        int32 V = Vertex.GetValue();
        if (!Source[V]) continue;
        auto& Vote = Votes.FindOrAdd(Root(V));
        ++Vote.Total;
        FName Neighbour = Nearest(*Source[V], Positions[Vertex]);
        if (!Neighbour.IsNone()) ++Vote.Counts.FindOrAdd(Neighbour);
    }
    for (auto& Pair : Votes)
    {
        auto& Vote = Pair.Value;
        for (const auto& Count : Vote.Counts)
            if (Count.Value * 2 > Vote.Total) Vote.Winner = Count.Key;
        if (Vote.Winner.IsNone()) return TEXT("布料源点无法唯一对应，请使用与当前模型配套的标记 FBX");
    }
    TMap<FVector3f, FName> Twins;
    Out.Init(NAME_None, N);
    for (auto Vertex : Desc.Vertices().GetElementIDs())
    {
        int32 V = Vertex.GetValue();
        if (!Source[V]) continue;
        const auto Block = Votes.FindChecked(Root(V)).Winner;
        Out[V] = Block;
        auto& Existing = Twins.FindOrAdd(Positions[Vertex], Block);
        if (Block != Existing) Existing = NAME_None;
    }
    for (auto Vertex : Desc.Vertices().GetElementIDs())
    {
        int32 V = Vertex.GetValue();
        if (Source[V]) continue;
        Out[V] = Twins.FindRef(Positions[Vertex]);
        if (Out[V].IsNone()) return TEXT("无法确定重复源点所属的布料区块");
    }
    return {};
}
}
