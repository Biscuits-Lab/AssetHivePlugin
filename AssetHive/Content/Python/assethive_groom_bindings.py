"""Warm only Groom bindings that reference a successfully updated monster mesh."""
import unreal


_pending = {}
_tick_handle = None
_loading = False


def _async_enabled():
    value = unreal.SystemLibrary.get_console_variable_int_value
    # UE falls back to a synchronous build when strand streaming is enabled.
    return value('Editor.AsyncGroomBindingCompilation') == 1 and not value('r.HairStrands.Streaming')


def _tick(_delta):
    global _tick_handle, _loading
    if _loading or not _pending:  # Package loading may pump a nested editor tick.
        return
    _loading = True
    (mesh_path, package), data = next(iter(_pending.items()))
    del _pending[mesh_path, package]
    try:
        if not _async_enabled() or not unreal.find_object(None, mesh_path):
            return
        # PostLoad starts UE's normal cache/compile path. Never call Build,
        # FinishAll or save the binding, including when the mesh is only a source.
        binding = data.get_asset()
        if not binding:
            unreal.log_warning('AssetHive Groom: 无法加载绑定 ' + package)
            return
        target = binding.get_editor_property('target_skeletal_mesh')
        if target and target.get_path_name() == mesh_path:
            if binding.get_editor_property('groom'):
                unreal.log('AssetHive Groom: 已预加载绑定 ' + package + ' -> ' + mesh_path)
            else:
                unreal.log_warning('AssetHive Groom: 绑定缺少毛发资源 ' + package)
    except Exception as error:
        unreal.log_warning('AssetHive Groom: 预加载失败 ' + package + ' ' + str(error))
    finally:
        _loading = False
        if not _pending:
            unreal.unregister_slate_post_tick_callback(_tick_handle)
            _tick_handle = None


def queue_for_mesh(mesh):
    """Look up disk dependencies only. Defer package loads to separate editor frames."""
    global _tick_handle
    path = mesh.get_path_name()
    registry = unreal.AssetRegistryHelpers.get_asset_registry()
    options = unreal.AssetRegistryDependencyOptions(include_hard_package_references=True,
                                                    include_soft_package_references=False)
    refs = registry.get_referencers(path.split('.', 1)[0], options)
    if not refs:
        return 0  # An empty package filter would search the entire project.
    binding_class = unreal.TopLevelAssetPath('/Script/HairStrandsCore', 'GroomBindingAsset')
    assets = registry.get_assets(unreal.ARFilter(package_names=list(refs), class_paths=[binding_class],
                                                include_only_on_disk_assets=True))
    if not assets:
        return 0
    if not _async_enabled():
        unreal.log_warning('AssetHive Groom: 异步编译不可用，跳过预加载 ' + path)
        return 0
    jobs = {(path, str(data.package_name)): data for data in assets}
    if _tick_handle is None:
        _tick_handle = unreal.register_slate_post_tick_callback(_tick)
    _pending.update(jobs)
    return len(jobs)
