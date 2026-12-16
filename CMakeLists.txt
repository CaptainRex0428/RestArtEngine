cmake_minimum_required(VERSION 3.24)
project(RestArtEngine VERSION 0.2.0 LANGUAGES CXX RC)
include(GNUInstallDirs)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
include(cmake/BuildAcceleration.cmake)
if(MSVC)
    add_compile_options(/utf-8)
endif()

if(NOT WIN32)
    message(FATAL_ERROR "RestArtEngine currently targets Windows with D3D11 or D3D12.")
endif()

# ufbx supports C++ compilation as well as C. Keep third-party diagnostics
# separate from engine code and pin the vendored source for offline builds.
add_library(ufbx STATIC vendor/ufbx/ufbx.c)
set_source_files_properties(vendor/ufbx/ufbx.c PROPERTIES LANGUAGE CXX)
target_include_directories(ufbx PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/ufbx>)

# Vendored Dear ImGui (Win32/DX11/DX12 backends) as its own library.
add_library(DearImGui STATIC
    vendor/imgui/imgui.cpp vendor/imgui/imgui_draw.cpp
    vendor/imgui/imgui_tables.cpp vendor/imgui/imgui_widgets.cpp
    vendor/imgui/backends/imgui_impl_win32.cpp vendor/imgui/backends/imgui_impl_dx11.cpp
    vendor/imgui/backends/imgui_impl_dx12.cpp)
target_include_directories(DearImGui PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/imgui>
    $<INSTALL_INTERFACE:include/RestArtEngine/ThirdParty/imgui>)
target_include_directories(DearImGui PRIVATE vendor/imgui/backends)
# These are consumer link requirements; do not merge import libraries into the archive.
target_link_libraries(DearImGui INTERFACE d3d11 d3d12 dxgi d3dcompiler dwmapi)

set(ASSET_FILE_SOURCES src/Assets/AssetFile.cpp src/Assets/MaterialGraph.cpp)

# The single engine executable: project manager, editor, and renderer.
# It owns the project selection screen and editor entry point; users build and
# run `RestArtEngine` directly. The project manager doubles as the version selector,
# so there is no separate project-manager target.
add_executable(RestArtEngine
    app/MinimalApp.cpp
    app/EditorSmoke.cpp
    app/ImportSmoke.cpp
    app/DiagnosticsSmoke.cpp
    app/GarbageCollectionSmoke.cpp
    app/HardwareRayTracingSmoke.cpp
    app/GlobalIlluminationSmoke.cpp
    app/LightingSmoke.cpp
    app/AntiAliasingSmoke.cpp
    app/AntiAliasingUiSmoke.cpp
    app/CameraSmoke.cpp
    app/NativeD3D12Smoke.cpp
    app/InspectorSmoke.cpp
    app/InspectorUiSmoke.cpp
    app/MeshAttributesSmoke.cpp
    app/RenderScaleSmoke.cpp
    app/MaterialRenderStateSmoke.cpp
    src/Core/Engine.cpp
    src/Core/GarbageCollector.cpp
    src/Core/TraceProfiler.cpp
    src/Core/RuntimeDiagnostics.cpp
    src/Renderer/FrameCaptureArchive.cpp
    src/Renderer/FrameCaptureMetadata.cpp
    src/Renderer/RenderBackend.cpp
    src/Renderer/SceneRenderer.cpp
    src/Renderer/D3D11/D3D11Rhi.cpp
    src/Renderer/D3D12/D3D12Rhi.cpp
    src/Renderer/Lighting.cpp
    src/Renderer/SelectionOutline.cpp
    src/Renderer/Pipelines/ScenePipeline.cpp
    src/Renderer/RenderFeatures.cpp
    src/Renderer/Passes/ShadowPass.cpp
    src/Renderer/D3D12/HardwareRayTracing.cpp
    src/Assets/AssetLibrary.cpp
    src/Assets/MeshQuery.cpp
    src/Assets/AssetImport.cpp
    src/Assets/AssetOperations.cpp
    src/Assets/FbxImporter.cpp
    src/Assets/AssetRegistry.cpp
    ${ASSET_FILE_SOURCES}
    src/Assets/AssetThumbnail.cpp
    src/Scene/World.cpp
    src/Project/Project.cpp
    src/ImGui/ImGuiLayer.cpp
    src/ImGui/EditorTheme.cpp
    src/ImGui/WindowChrome.cpp
    src/Editor/EditorDockManager.cpp
    src/Editor/EditorCommands.cpp
    src/Editor/EditorConsole.cpp
    src/Editor/EditorStatusBar.cpp
    src/Editor/SceneEditor.cpp
    src/Editor/ProjectSettings.cpp
    src/Editor/DiagnosticsPanel.cpp
    src/Editor/UndoStack.cpp
    src/Editor/ViewportInteraction.cpp
    src/Editor/LoadingScreen.cpp
    src/Editor/LoadingScreenRenderer.cpp
    vendor/ImGuizmo/src/ImGuizmo.cpp
    RestArtEngine.rc)
# HLSL sources are listed for editing in IDEs; the build never compiles them.
file(GLOB_RECURSE RENDER_SHADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/Shaders/*.hlsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/Shaders/*.hlsli")
target_sources(RestArtEngine PRIVATE ${RENDER_SHADERS})
set_source_files_properties(${RENDER_SHADERS} PROPERTIES HEADER_FILE_ONLY TRUE)
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}/Shaders" PREFIX "Shaders" FILES ${RENDER_SHADERS})
target_include_directories(RestArtEngine PRIVATE
    include
    vendor/nlohmann/single_include
    vendor/imgui
    vendor/imgui/backends
    vendor/ImGuizmo/src)
target_link_libraries(RestArtEngine PRIVATE DearImGui ufbx d3d11 d3d12 dxgi dxguid d3dcompiler dwmapi comdlg32)

# DXC is loaded dynamically: devices without DXR retain the DX11 renderer.
# Ship the compiler and its matching validator beside the executable so a
# released engine does not depend on the user's PATH or SDK installation.
get_filename_component(WINDOWS_KITS_ROOT
    "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots;KitsRoot10]" ABSOLUTE)
set(DXC_RUNTIME_DIRECTORY "" CACHE PATH "Directory containing matching x64 dxcompiler.dll and dxil.dll")
if(NOT DXC_RUNTIME_DIRECTORY)
    file(GLOB DXC_RUNTIME_CANDIDATES "${WINDOWS_KITS_ROOT}/bin/*/x64/dxcompiler.dll")
    list(SORT DXC_RUNTIME_CANDIDATES COMPARE NATURAL ORDER DESCENDING)
    foreach(DXC_COMPILER IN LISTS DXC_RUNTIME_CANDIDATES)
        get_filename_component(DXC_CANDIDATE_DIR "${DXC_COMPILER}" DIRECTORY)
        if(EXISTS "${DXC_CANDIDATE_DIR}/dxil.dll")
            set(DXC_RUNTIME_DIRECTORY "${DXC_CANDIDATE_DIR}")
            break()
        endif()
    endforeach()
endif()
if(EXISTS "${DXC_RUNTIME_DIRECTORY}/dxcompiler.dll" AND EXISTS "${DXC_RUNTIME_DIRECTORY}/dxil.dll")
    add_custom_command(TARGET RestArtEngine POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${DXC_RUNTIME_DIRECTORY}/dxcompiler.dll" "${DXC_RUNTIME_DIRECTORY}/dxil.dll"
            "$<TARGET_FILE_DIR:RestArtEngine>"
        COMMENT "Copy DXC runtime and DXIL validator")
    install(FILES "${DXC_RUNTIME_DIRECTORY}/dxcompiler.dll" "${DXC_RUNTIME_DIRECTORY}/dxil.dll"
        DESTINATION ${CMAKE_INSTALL_BINDIR})
else()
    message(WARNING "DXC runtime not found. Set DXC_RUNTIME_DIRECTORY to enable hardware ray tracing in the built engine.")
endif()
target_compile_definitions(RestArtEngine PRIVATE UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
if(MSVC)
    target_compile_options(RestArtEngine PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(RestArtEngine PRIVATE -Wall -Wextra -Wpedantic)
endif()
# Vendored ImGuizmo is compiled under /W4; silence its signed/unsigned noise.
set_source_files_properties(vendor/ImGuizmo/src/ImGuizmo.cpp PROPERTIES
    COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:MSVC>:/wd4245>")
# Optional PCH/unity settings; MSBuild /MP is enabled separately for all targets.
if(RA_UNITY_BUILD)
    # Every app/* smoke driver carries its own anonymous-namespace harness
    # helpers with identical names (require, savePixels, ...); merging those TUs
    # into one jumbo unit would be a guaranteed redefinition error. Keep them as
    # individual TUs, and keep the vendored ImGuizmo TU independent as well.
    file(GLOB RA_APP_SMOKE_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/app/*.cpp")
    set_source_files_properties(${RA_APP_SMOKE_SOURCES} vendor/ImGuizmo/src/ImGuizmo.cpp
        PROPERTIES SKIP_UNITY_BUILD_INCLUSION TRUE)
endif()
ra_apply_build_acceleration(RestArtEngine)
set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT RestArtEngine)

include(CTest)
# Developer-only asset regeneration; shipped containers require no generator at runtime.
add_executable(GenerateEngineMeshes EXCLUDE_FROM_ALL tools/GenerateEngineMeshes.cpp
    src/Assets/AssetLibrary.cpp src/Assets/FbxImporter.cpp ${ASSET_FILE_SOURCES} src/Assets/AssetThumbnail.cpp)
target_include_directories(GenerateEngineMeshes PRIVATE include vendor/nlohmann/single_include)
target_link_libraries(GenerateEngineMeshes PRIVATE ufbx)
target_compile_definitions(GenerateEngineMeshes PRIVATE NOMINMAX)
add_executable(GenerateCornellBox EXCLUDE_FROM_ALL tools/GenerateCornellBox.cpp
    src/Assets/AssetLibrary.cpp src/Assets/FbxImporter.cpp ${ASSET_FILE_SOURCES}
    src/Assets/AssetThumbnail.cpp src/Scene/World.cpp)
target_include_directories(GenerateCornellBox PRIVATE include vendor/nlohmann/single_include)
target_link_libraries(GenerateCornellBox PRIVATE ufbx)
target_compile_definitions(GenerateCornellBox PRIVATE NOMINMAX)
if(MSVC)
    target_compile_options(GenerateCornellBox PRIVATE /W4 /permissive- /utf-8)
endif()
if(BUILD_TESTING)
    add_executable(D3D12RhiTests tests/D3D12RhiTests.cpp src/Renderer/D3D12/D3D12Rhi.cpp)
    target_include_directories(D3D12RhiTests PRIVATE include)
    target_compile_definitions(D3D12RhiTests PRIVATE NOMINMAX)
    target_link_libraries(D3D12RhiTests PRIVATE d3d12 dxgi dxguid d3dcompiler)
    if(MSVC)
        target_compile_options(D3D12RhiTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME D3D12RhiTests COMMAND D3D12RhiTests)
    add_executable(RhiTests tests/RhiTests.cpp src/Renderer/D3D11/D3D11Rhi.cpp)
    target_include_directories(RhiTests PRIVATE include)
    target_compile_definitions(RhiTests PRIVATE NOMINMAX)
    target_link_libraries(RhiTests PRIVATE d3d11 dxgi dxguid d3dcompiler)
    if(MSVC)
        target_compile_options(RhiTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME RhiTests COMMAND RhiTests)
    add_executable(BackendSelectionTests tests/BackendSelectionTests.cpp)
    target_include_directories(BackendSelectionTests PRIVATE include)
    if(MSVC)
        target_compile_options(BackendSelectionTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME BackendSelectionTests COMMAND BackendSelectionTests)
    add_executable(CameraMathTests tests/CameraMathTests.cpp)
    target_include_directories(CameraMathTests PRIVATE include)
    target_compile_definitions(CameraMathTests PRIVATE NOMINMAX)
    if(MSVC)
        target_compile_options(CameraMathTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME CameraMathTests COMMAND CameraMathTests)
    foreach(MESH_ATTRIBUTE_TEST IN ITEMS MeshAttributeTests MeshSlotSceneTests)
        add_executable(${MESH_ATTRIBUTE_TEST} tests/${MESH_ATTRIBUTE_TEST}.cpp
            src/Assets/AssetImport.cpp src/Assets/AssetOperations.cpp src/Assets/FbxImporter.cpp
            src/Assets/AssetLibrary.cpp src/Assets/AssetRegistry.cpp src/Assets/MeshQuery.cpp
            ${ASSET_FILE_SOURCES} src/Assets/AssetThumbnail.cpp src/Scene/World.cpp)
        target_include_directories(${MESH_ATTRIBUTE_TEST} PRIVATE include vendor/nlohmann/single_include)
        target_link_libraries(${MESH_ATTRIBUTE_TEST} PRIVATE ufbx)
        target_compile_definitions(${MESH_ATTRIBUTE_TEST} PRIVATE UNICODE _UNICODE NOMINMAX)
        if(MSVC)
            target_compile_options(${MESH_ATTRIBUTE_TEST} PRIVATE /W4 /permissive- /utf-8)
        endif()
        add_test(NAME ${MESH_ATTRIBUTE_TEST} COMMAND ${MESH_ATTRIBUTE_TEST})
    endforeach()
    add_executable(LightingPackingTests tests/LightingPackingTests.cpp src/Renderer/Lighting.cpp)
    target_include_directories(LightingPackingTests PRIVATE include vendor/nlohmann/single_include)
    target_compile_definitions(LightingPackingTests PRIVATE NOMINMAX)
    if(MSVC)
        target_compile_options(LightingPackingTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME LightingPackingTests COMMAND LightingPackingTests)
    add_executable(RenderPipelineTests tests/RenderPipelineTests.cpp
        src/Renderer/Pipelines/ScenePipeline.cpp src/Renderer/RenderFeatures.cpp)
    target_include_directories(RenderPipelineTests PRIVATE include)
    target_compile_definitions(RenderPipelineTests PRIVATE NOMINMAX)
    if(MSVC)
        target_compile_options(RenderPipelineTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME RenderPipelineTests COMMAND RenderPipelineTests)
    add_executable(WorldVoxelCoverageTests tests/WorldVoxelCoverageTests.cpp)
    target_include_directories(WorldVoxelCoverageTests PRIVATE src/Renderer)
    target_compile_definitions(WorldVoxelCoverageTests PRIVATE NOMINMAX)
    if(MSVC)
        target_compile_options(WorldVoxelCoverageTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME WorldVoxelCoverageTests COMMAND WorldVoxelCoverageTests)
    add_executable(EditorConsoleTests tests/EditorConsoleTests.cpp src/Editor/EditorConsole.cpp src/Core/RuntimeDiagnostics.cpp)
    target_include_directories(EditorConsoleTests PRIVATE include)
    if(MSVC)
        target_compile_options(EditorConsoleTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME EditorConsoleTests COMMAND EditorConsoleTests)
    add_executable(ScenePresentationTests tests/ScenePresentationTests.cpp
        src/Assets/AssetLibrary.cpp src/Assets/FbxImporter.cpp
        ${ASSET_FILE_SOURCES} src/Assets/AssetThumbnail.cpp src/Scene/World.cpp)
    target_include_directories(ScenePresentationTests PRIVATE include vendor/nlohmann/single_include)
    target_link_libraries(ScenePresentationTests PRIVATE ufbx)
    target_compile_definitions(ScenePresentationTests PRIVATE UNICODE _UNICODE NOMINMAX)
    if(MSVC)
        target_compile_options(ScenePresentationTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME ScenePresentationTests COMMAND ScenePresentationTests)
    add_executable(MaterialRenderStateTests tests/MaterialRenderStateTests.cpp
        ${ASSET_FILE_SOURCES} src/Assets/AssetThumbnail.cpp
        src/Assets/AssetLibrary.cpp src/Assets/FbxImporter.cpp)
    target_include_directories(MaterialRenderStateTests PRIVATE include vendor/nlohmann/single_include)
    target_link_libraries(MaterialRenderStateTests PRIVATE ufbx)
    target_compile_definitions(MaterialRenderStateTests PRIVATE NOMINMAX)
    if(MSVC)
        target_compile_options(MaterialRenderStateTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME MaterialRenderStateTests COMMAND MaterialRenderStateTests)
    add_executable(MeshQueryTests tests/MeshQueryTests.cpp src/Assets/MeshQuery.cpp
        ${ASSET_FILE_SOURCES} src/Assets/AssetThumbnail.cpp)
    target_include_directories(MeshQueryTests PRIVATE include vendor/nlohmann/single_include)
    target_compile_definitions(MeshQueryTests PRIVATE NOMINMAX)
    if(MSVC)
        target_compile_options(MeshQueryTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME MeshQueryTests COMMAND MeshQueryTests)
    add_executable(ProjectSettingsTests tests/ProjectSettingsTests.cpp src/Project/Project.cpp)
    target_include_directories(ProjectSettingsTests PRIVATE include vendor/nlohmann/single_include)
    target_compile_definitions(ProjectSettingsTests PRIVATE UNICODE _UNICODE NOMINMAX)
    if(MSVC)
        target_compile_options(ProjectSettingsTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME ProjectSettingsTests COMMAND ProjectSettingsTests)
    add_executable(AntiAliasingProjectTests tests/AntiAliasingProjectTests.cpp src/Project/Project.cpp)
    target_include_directories(AntiAliasingProjectTests PRIVATE include vendor/nlohmann/single_include)
    target_compile_definitions(AntiAliasingProjectTests PRIVATE UNICODE _UNICODE NOMINMAX)
    if(MSVC)
        target_compile_options(AntiAliasingProjectTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME AntiAliasingProjectTests COMMAND AntiAliasingProjectTests)
    add_executable(TraceProfilerTests tests/TraceProfilerTests.cpp src/Core/TraceProfiler.cpp src/Core/RuntimeDiagnostics.cpp)
    target_include_directories(TraceProfilerTests PRIVATE include vendor/nlohmann/single_include)
    target_compile_definitions(TraceProfilerTests PRIVATE UNICODE _UNICODE NOMINMAX)
    if(MSVC)
        target_compile_options(TraceProfilerTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME TraceProfilerTests COMMAND TraceProfilerTests)
    add_executable(FrameCaptureArchiveTests tests/FrameCaptureArchiveTests.cpp src/Renderer/FrameCaptureArchive.cpp)
    add_executable(FrameCaptureMetadataTests tests/FrameCaptureMetadataTests.cpp src/Renderer/FrameCaptureMetadata.cpp
        src/Renderer/Pipelines/ScenePipeline.cpp)
    add_executable(RuntimeDiagnosticsTests tests/RuntimeDiagnosticsTests.cpp src/Core/RuntimeDiagnostics.cpp
        src/Core/TraceProfiler.cpp src/Editor/EditorConsole.cpp)
    add_executable(RhiInspectionTests tests/RhiInspectionTests.cpp)
    foreach(diagnosticTest FrameCaptureArchiveTests FrameCaptureMetadataTests RuntimeDiagnosticsTests RhiInspectionTests)
        target_include_directories(${diagnosticTest} PRIVATE include src vendor/nlohmann/single_include)
        target_compile_definitions(${diagnosticTest} PRIVATE UNICODE _UNICODE NOMINMAX)
        if(MSVC)
            target_compile_options(${diagnosticTest} PRIVATE /W4 /permissive- /utf-8)
        endif()
        add_test(NAME ${diagnosticTest} COMMAND ${diagnosticTest})
    endforeach()
    add_executable(EngineContentTests tests/EngineContentTests.cpp
        src/Assets/AssetLibrary.cpp src/Assets/FbxImporter.cpp src/Assets/AssetRegistry.cpp
        ${ASSET_FILE_SOURCES} src/Assets/AssetThumbnail.cpp src/Scene/World.cpp)
    target_include_directories(EngineContentTests PRIVATE include vendor/nlohmann/single_include)
    target_link_libraries(EngineContentTests PRIVATE ufbx)
    target_compile_definitions(EngineContentTests PRIVATE UNICODE _UNICODE NOMINMAX)
    if(MSVC)
        target_compile_options(EngineContentTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME EngineContentTests COMMAND EngineContentTests "${CMAKE_CURRENT_SOURCE_DIR}/Content")
    add_executable(ContentBrowserTests tests/ContentBrowserTests.cpp
        src/Assets/AssetLibrary.cpp src/Assets/FbxImporter.cpp src/Assets/AssetRegistry.cpp
        ${ASSET_FILE_SOURCES} src/Assets/AssetThumbnail.cpp)
    target_include_directories(ContentBrowserTests PRIVATE include vendor/nlohmann/single_include)
    target_link_libraries(ContentBrowserTests PRIVATE ufbx)
    target_compile_definitions(ContentBrowserTests PRIVATE UNICODE _UNICODE NOMINMAX)
    if(MSVC)
        target_compile_options(ContentBrowserTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME ContentBrowserTests COMMAND ContentBrowserTests)
    add_executable(AssetImportTests tests/AssetImportTests.cpp
        src/Assets/AssetImport.cpp src/Assets/FbxImporter.cpp
        src/Assets/AssetLibrary.cpp src/Assets/AssetRegistry.cpp
        ${ASSET_FILE_SOURCES} src/Assets/AssetThumbnail.cpp)
    target_include_directories(AssetImportTests PRIVATE include vendor/nlohmann/single_include)
    target_link_libraries(AssetImportTests PRIVATE ufbx)
    target_compile_definitions(AssetImportTests PRIVATE UNICODE _UNICODE NOMINMAX)
    if(MSVC)
        target_compile_options(AssetImportTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME AssetImportTests COMMAND AssetImportTests)
    add_executable(AssetLifecycleTests tests/AssetLifecycleTests.cpp
        src/Assets/AssetImport.cpp src/Assets/AssetOperations.cpp src/Assets/FbxImporter.cpp
        src/Assets/AssetLibrary.cpp src/Assets/AssetRegistry.cpp
        ${ASSET_FILE_SOURCES} src/Assets/AssetThumbnail.cpp src/Scene/World.cpp)
    target_include_directories(AssetLifecycleTests PRIVATE include vendor/nlohmann/single_include)
    target_link_libraries(AssetLifecycleTests PRIVATE ufbx)
    target_compile_definitions(AssetLifecycleTests PRIVATE UNICODE _UNICODE NOMINMAX)
    if(MSVC)
        target_compile_options(AssetLifecycleTests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME AssetLifecycleTests COMMAND AssetLifecycleTests)
    foreach(PERSISTENCE_TEST IN ITEMS MeshPersistenceTests ScenePersistenceTests MaterialPersistenceTests LightTests CameraPersistenceTests)
        add_executable(${PERSISTENCE_TEST} tests/${PERSISTENCE_TEST}.cpp
            src/Assets/AssetImport.cpp src/Assets/FbxImporter.cpp
            src/Assets/AssetLibrary.cpp src/Assets/AssetRegistry.cpp
            ${ASSET_FILE_SOURCES} src/Assets/AssetThumbnail.cpp src/Scene/World.cpp)
        target_include_directories(${PERSISTENCE_TEST} PRIVATE include vendor/nlohmann/single_include)
        target_link_libraries(${PERSISTENCE_TEST} PRIVATE ufbx)
        target_compile_definitions(${PERSISTENCE_TEST} PRIVATE UNICODE _UNICODE NOMINMAX)
        if(MSVC)
            target_compile_options(${PERSISTENCE_TEST} PRIVATE /W4 /permissive- /utf-8)
        endif()
        add_test(NAME ${PERSISTENCE_TEST} COMMAND ${PERSISTENCE_TEST})
    endforeach()
    add_executable(GarbageCollectorTests tests/GarbageCollectorTests.cpp src/Core/GarbageCollector.cpp)
    target_include_directories(GarbageCollectorTests PRIVATE include vendor/nlohmann/single_include)
    target_compile_definitions(GarbageCollectorTests PRIVATE UNICODE _UNICODE NOMINMAX)
    add_test(NAME GarbageCollectorTests COMMAND GarbageCollectorTests)
    add_executable(LoadingScreenTests tests/LoadingScreenTests.cpp src/Editor/LoadingScreen.cpp)
    target_include_directories(LoadingScreenTests PRIVATE include)
    target_link_libraries(LoadingScreenTests PRIVATE DearImGui windowscodecs ole32)
    add_test(NAME LoadingScreenTests COMMAND LoadingScreenTests "${CMAKE_CURRENT_SOURCE_DIR}/assets/load/load.png")
endif()

install(TARGETS RestArtEngine DearImGui EXPORT RestArtEngineTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES Engine.raeengine DESTINATION .)
install(DIRECTORY Shaders/ DESTINATION Shaders)
install(DIRECTORY Content/ DESTINATION Content)
install(DIRECTORY Projects/Sandbox/ DESTINATION Projects/Sandbox)
install(DIRECTORY assets/load/ DESTINATION assets/load)
install(DIRECTORY vendor/imgui/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/RestArtEngine/ThirdParty/imgui
    FILES_MATCHING PATTERN "*.h")
install(FILES vendor/imgui/LICENSE.txt DESTINATION ${CMAKE_INSTALL_DATADIR}/RestArtEngine/licenses RENAME imgui-LICENSE.txt)
install(FILES vendor/ufbx/LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/RestArtEngine/licenses RENAME ufbx-LICENSE.txt)
install(EXPORT RestArtEngineTargets FILE RestArtEngineTargets.cmake NAMESPACE RestArtEngine::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/RestArtEngine)
