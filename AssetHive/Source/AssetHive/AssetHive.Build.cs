using UnrealBuildTool;

public class AssetHive : ModuleRules
{
    public AssetHive(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

        PublicDependencyModuleNames.AddRange(new[]
        {
            "Core",
            "CoreUObject",
            "Engine",
            "AssetHiveRuntime",
            "DeveloperSettings",
            "Projects",
            "Slate",
            "SlateCore"
        });

        PrivateDependencyModuleNames.AddRange(new[]
        {
            "RenderCore",
            "RHI",
            "AssetTools",
            "SourceControl",
            "AssetRegistry",
            "ContentBrowser",
            "PropertyEditor",
            "EditorFramework",
            "Foliage",
            "Json",
            "JsonUtilities",
            "PythonScriptPlugin",
            "DynamicWind",
            "DynamicWindEditor",
            "LevelEditor",
            "MaterialEditor",
            "UnrealEd",
            "HairStrandsCore",
            "HairStrandsEditor",
            "MeshDescription",
            "StaticMeshDescription",
            "SkeletalMeshDescription",
            "MeshConversion",
            "DynamicMesh",
            "GeometryCore",
            "AnimationCore",
            "ClothingSystemRuntimeCommon",
            "ChaosClothAssetEngine", "DataflowCore", "DataflowEngine", "ClothingSystemRuntimeInterface",
            "InterchangeEngine", "InterchangeCore",
            "MeshReductionInterface",
            "MeshUtilitiesCommon",
            "PhysicsUtilities",
            "StaticMeshEditor",
            "SkeletalMeshUtilitiesCommon",
            "TargetPlatform",
            "ToolMenus",
            "InputCore",
            "Sockets",
            "Networking"
        });
        AddEngineThirdPartyPrivateStaticDependencies(Target, "FBX");
    }
}
