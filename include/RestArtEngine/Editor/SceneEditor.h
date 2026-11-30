#pragma once

#include <RestArtEngine/Scene/World.h>
#include <RestArtEngine/Core/GarbageCollector.h>
#include <RestArtEngine/Core/LoadProgress.h>
#include <RestArtEngine/Project/Project.h>
#include <RestArtEngine/Editor/ViewportInteraction.h>
#include <RestArtEngine/Renderer/SceneRenderer.h>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <unordered_set>
#include <RestArtEngine/Editor/EditorDockManager.h>
#include <RestArtEngine/Editor/UndoStack.h>
#include <RestArtEngine/Editor/EditorCommands.h>
#include <RestArtEngine/Editor/EditorConsole.h>
#include <RestArtEngine/Editor/DiagnosticsPanel.h>
#include <RestArtEngine/Assets/AssetRegistry.h>
#include <RestArtEngine/Assets/AssetImport.h>

namespace rae::editor {

// UI orchestration is isolated from the runtime scene/assets and renderer.
class SceneEditor {
public:
    bool initialize(const project::ProjectPaths&, renderer::SceneRenderer&, std::string& error,
        const LoadProgress& progress = {});
    // Apply the scene's authored opening view without modifying the bookmark.
    void applyStartupCamera(renderer::SceneSettings& settings);
    scene::ActorId createCameraActor(const renderer::SceneSettings&, bool fromView = true);
    bool setCameraView(renderer::SceneSettings& settings, scene::ActorId id, bool pilot = false);
    void returnToFreeCamera(renderer::SceneSettings& settings) { viewport_.stopCameraNavigation(world_); viewport_.returnToFreeCamera(settings); }
    bool cameraNavigating() const { return viewport_.isCameraNavigating(); }
    bool setDefaultCamera(scene::ActorId id);
    ViewportInteraction::CameraMode cameraViewMode() const { return viewport_.cameraMode(); }
    scene::ActorId viewedCamera() const { return viewport_.viewedCamera(); }
    const std::array<float, 4>& cameraImageRect() const { return viewport_.imageRect(); }
    void setQuadView(bool enabled) { pendingQuadView_ = enabled ? 1 : 0; }
    bool quadView() const { return quadView_; }
    void setActiveViewport(int index) { if (index >= 0 && index < 4) pendingActiveViewport_ = index; }
    int activeViewportIndex() const { return activeViewport_; }
    void setViewportMaximized(bool enabled) { pendingMaximized_ = enabled ? 1 : 0; }
    bool viewportMaximized() const { return viewportMaximized_; }
    const std::array<float, 4>& viewportImageRect(int index) const {
        return index == activeViewport_ ? viewport_.imageRect() : otherViewports_[static_cast<std::size_t>(std::clamp(index, 0, 3))].imageRect();
    }
    void showCameraPreview(scene::ActorId id) { cameraPreviewActor_ = id; cameraPreviewOpen_ = true; }
    void closeCameraPreview() { cameraPreviewOpen_ = false; cameraPreviewFocused_ = false; }
    // Borrowed service; the caller keeps it alive until detached or editor destruction.
    void setGarbageCollector(rae::GarbageCollector* gc, const std::filesystem::path& settingsPath);
    void draw(renderer::SceneSettings&, renderer::SceneRenderer&, bool& vsync, bool& capture,
              bool mainSurfaceVisible = true);
    // Also submitted while the scene window is minimized or its UI is hidden.
    // The tool keeps the same material/shader drafts when its OS window closes.
    void drawMaterialWindow(renderer::SceneRenderer&);
    void selectMaterial(assets::AssetId);
    void resetLayout() { dockManager_.resetLayout(); }
    void requestClose() { closeRequested_ = true; }
    bool drawCloseDialog(renderer::SceneRenderer&); // true only after explicit exit or a clean close
    scene::World& world() { return world_; }
    assets::AssetLibrary& assets() { return assets_; }
    // Current parameter draft for rendering only; Apply and Save keep their
    // existing commit/persistence boundaries. Valid until the next editor edit.
    [[nodiscard]] const assets::MaterialAsset* materialPreview() const;
    // Content tree cache; the editor rescans it after every file operation.
    [[nodiscard]] const assets::AssetRegistry& assetRegistry() const noexcept { return registry_; }
    // Scene currently bound to the editor. Starts at the project default scene and
    // changes when the Content browser opens another one.
    [[nodiscard]] const std::filesystem::path& scenePath() const noexcept { return scenePath_; }
    // Selects a Content key (project-relative, "" = Project root; "engine://" = Engine root). Used by
    // the browser breadcrumb and by tests that need a deterministic view.
    void selectContentFolder(std::string folder);
    // Opens the asset details window for a content-relative path (also used by
    // tests to verify the inspector without double-clicking).
    void showAssetDetails(std::string relativePath);
    void closeAssetDetails() { assetDetailsOpen_ = false; assetDetailsFocused_ = false; }
    void showDiagnostics(DiagnosticsTab tab = DiagnosticsTab::Profiler) { diagnosticsPanel_.show(tab); }
    void closeDiagnostics() { diagnosticsPanel_.close(); }
    [[nodiscard]] bool diagnosticsOpen() const noexcept { return diagnosticsPanel_.isOpen(); }
    void showProjectSettings() { projectSettingsOpen_ = true; projectSettingsFocusRequested_ = true; }
    void closeProjectSettings() { projectSettingsOpen_ = false; projectSettingsFocused_ = false; }
    [[nodiscard]] bool projectSettingsOpen() const noexcept { return projectSettingsOpen_; }
    [[nodiscard]] bool projectSettingsDirty() const noexcept { return projectSettingsDirty_; }
    // Switches the Content browser between the list and the thumbnail grid.
    void setContentGridView(bool grid) { contentGridView_ = grid; }
    void setContentSearch(std::string search) { contentQuery_.search = std::move(search); }
    void setContentTypeFilter(assets::AssetType type) { contentQuery_.type = type; }
    void setContentRecursive(bool recursive) { contentQuery_.recursive = recursive; }
    void setContentSort(assets::AssetSort sort, bool descending = false) { contentQuery_.sort = sort; contentQuery_.descending = descending; }
    [[nodiscard]] const std::string& contentFolder() const noexcept { return contentFolder_; }
    [[nodiscard]] std::vector<const assets::AssetEntry*> visibleContentEntries() const;
    bool navigateContentBack();
    bool navigateContentForward();
    bool navigateContentUp();
    void selectContentAsset(std::string path);
    // Save a new Project material without applying/saving unrelated drafts or assets.
    bool copyMaterialToProject(assets::AssetId source, std::string& error);
    // Content actions retain asset identity and never alter the external source.
    // An empty override reuses the recorded source. These are also the menu's
    // execution paths; callers of delete must obtain user confirmation first.
    bool reimportContentAsset(std::string_view relativePath, const std::filesystem::path& sourceOverride,
        std::string& error);
    bool deleteContentAsset(std::string_view relativePath, std::string& error);
    [[nodiscard]] const std::string& selectedContentAsset() const noexcept { return selectedAsset_; }
    // Native drops are queued between frames, then checked against the visible
    // Content asset area before entering the same pipeline as Import....
    // Coordinates use the current ImGui coordinate space (desktop with viewports).
    void queueExternalImport(std::vector<std::filesystem::path> sources, float x, float y, unsigned sourceViewport);
    [[nodiscard]] const assets::AssetImportReport& lastImportReport() const noexcept { return importReport_; }
    void closeImportResults() { importResultsOpen_ = false; importResultsFocused_ = false; }
    bool openScene(const std::filesystem::path& path, std::string& error);
    bool createScene(const std::filesystem::path& path, std::string& error);
    // Save scene references only; referenced assets must already be published.
    bool saveSceneAs(const std::filesystem::path& path, std::string& error);
    // Save one applied material without saving Actors or other assets/drafts.
    bool saveMaterialAsset(assets::AssetId id, std::string& error);
    scene::ActorId selectedActor() const { return selectedActor_; }
    // Full selection; the primary Actor (gizmo pivot / Scene and Details target) is selectedActor().
    [[nodiscard]] const std::vector<scene::ActorId>& selection() const noexcept { return selection_; }
    [[nodiscard]] bool isSelected(scene::ActorId id) const;
    // Editor transactions (Ctrl+Z / Ctrl+Y). Exposed so the self-test and any
    // future command palette drive exactly the same path as the Edit menu.
    bool undo();
    bool redo();
    [[nodiscard]] const UndoStack& undoStack() const noexcept { return undo_; }
    // Editor command registry (shortcuts + Edit menu). Exposed for tests so the
    // same ids the UI uses can be invoked and their enablement inspected.
    [[nodiscard]] const EditorCommandRegistry& commands() const noexcept { return commands_; }
    // Engine/editor commands; the same callbacks are used by the bottom console.
    ConsoleResult executeConsoleCommand(std::string_view command);
    [[nodiscard]] const EditorConsole& console() const noexcept { return console_; }
private:
    bool drawViewports(renderer::SceneSettings&, renderer::SceneRenderer&, bool mainSurfaceVisible);
    void resetViewportBindings();
    void switchActiveViewport(renderer::SceneSettings&, int index);
    std::array<ViewportInteraction, 4> otherViewports_;
    std::array<renderer::SceneSettings, 4> viewportSettings_;
    bool quadView_ = false, viewportMaximized_ = false, viewportsInitialized_ = false;
    int activeViewport_ = 0, pendingActiveViewport_ = -1, pendingQuadView_ = -1, pendingMaximized_ = -1;
    renderer::SceneSettings* cameraSettings_ = nullptr; // borrowed during draw
    void drawCameraDetails(scene::Actor& actor);
    void pushCameraEdit(scene::ActorId, const scene::Transform&, const camera::Lens&,
                        const scene::Transform&, const camera::Lens&, const char* label);
    camera::Lens cameraDetailsBefore_;
    void drawCameraPreview(renderer::SceneRenderer&);
    scene::ActorId cameraPreviewActor_ = 0;
    bool cameraPreviewOpen_ = false, cameraPreviewFocused_ = false;
    std::string cameraPreviewError_;
    bool startupCameraPending_ = false;
    void registerConsole(renderer::SceneRenderer& renderer);
    void drawStatusBar(renderer::SceneRenderer& renderer, float height);
    void drawOutputLog();
    void drawConsoleInput(const char* id, float width, bool acceptFocusRequest);
    void recordConsoleStatus();
    EditorConsole console_;
    std::array<char, 4097> consoleInput_{};
    std::array<char, 128> consoleFilter_{};
    std::string consoleLastStatus_;
    bool consoleInputActive_ = false, outputLogFocused_ = false;
    bool outputLogOpen_ = false, consoleFocusRequested_ = false;
    bool outputLogFocusRequested_ = false, outputAutoScroll_ = true;
    bool validateSceneReferences(const scene::World& world, std::string& error) const;
    void drawOutliner();
    void drawScene(const renderer::SceneRenderer& renderer);
    void drawSceneLighting(renderer::SceneSettings& settings);
    void setSceneBackground(bool black);
    // Toggles one Actor's visibility as a single undoable edit.
    void setActorVisible(scene::ActorId id, bool visible);
    void drawInstanceDetails();
    void selectActor(scene::ActorId id, bool additive);
    void deleteSelectedActor();
    void duplicateSelectedActor();
    void duplicateForDrag();
    bool createMeshActor(assets::AssetId mesh, const scene::Transform& transform, const std::string& label);
    void createLightActor(scene::LightType type);
    void drawLightDetails(scene::Actor& actor);
    void pushLightEdit(scene::ActorId id, const scene::LightComponent& before,
                       const scene::LightComponent& after, const char* field);
    void assignActorMaterial(scene::ActorId actor, assets::AssetId material, std::size_t slot = 0);
    void registerCommands();
    void drawEditMenu();
    // Flips visibility for every selected Actor as one undoable edit (H).
    void toggleSelectedVisibility();
    void drawUiMenu();
    void drawDebugMenu(renderer::SceneRenderer& renderer);
    void drawProjectMenu();
    void drawProjectSettings(renderer::SceneSettings&, renderer::SceneRenderer&);
    void syncProjectSettings(const renderer::SceneSettings&);
    bool saveProjectSettings();
    void drawGarbageCollection();
    void drawOutlineSettings();
    bool commandButton(std::string_view id);
    // Records the mutation that just happened; both directions are captured as
    // copies so replaying never reads the live selection.
    void pushActorCreated(scene::Actor actor, const std::string& label);
    // Scene-panel transform edit: one merged entry per finished drag.
    void pushDetailsTransform(scene::ActorId id, const scene::Transform& before,
                             const scene::Transform& after, const char* field);
    // Tracks gizmo drags: remembers the last settled transform, then commits one
    // undo entry when the drag ends (UE-style scope around the interaction).
    void trackTransformEdit();
    scene::LightComponent lightDetailsBefore_;
    void eraseActor(scene::ActorId id);
    void insertActor(std::size_t index, const scene::Actor& actor);
    void drawAssets();
    void drawFolderTreeNode(const std::string& folder);
    void drawAssetRows();
    void drawAssetGrid();
    void drawAssetItemActions(const assets::AssetEntry&);
    void drawContentFolderTarget(const std::string&);
    void processContentActions();
    [[nodiscard]] std::string contentDeleteReason(const assets::AssetEntry&) const;
    void drawContentDialogs();
    // Double-click: opens the asset details window. "Open" inside it (or the
    // context menu) runs the type-specific action.
    void openAssetDetails(const assets::AssetEntry& entry);
    void activateAsset(const assets::AssetEntry& entry);
    void drawAssetDetails(renderer::SceneRenderer& renderer);
    void requestSceneOpen(const std::filesystem::path& path);
    void refreshContent(const LoadProgress& progress = {});
    void drawMaterial(renderer::SceneRenderer&, bool graphPage = false);
    void drawMaterialParameters();
    void drawMaterialGraph(renderer::SceneRenderer&);
    void resetGraphEditor();
    void restoreDraftGraph(const assets::MaterialGraph&);
    void drawShader(renderer::SceneRenderer&);
    void chooseImportFiles();
    void chooseReimportFile(const std::string& relativePath);
    void importFiles(const std::vector<std::filesystem::path>& sources, std::string_view destinationFolder);
    void processExternalImports();
    void drawImportResults();
    bool applyMaterial();
    void discardMaterial();
    bool saveScene(renderer::SceneRenderer* renderer = nullptr);
    bool saveAll(renderer::SceneRenderer&);
    bool dirty(const renderer::SceneRenderer&) const;

    project::ProjectPaths project_;
    assets::AssetRegistry registry_;
    std::filesystem::path scenePath_;
    std::string contentFolder_;    // source-qualified registry folder key
    std::string selectedAsset_;    // source-qualified registry entry key
    std::string renameBuffer_, newFolderBuffer_;
    std::string renameTarget_, deleteTarget_;
    bool renameOpen_ = false, newFolderOpen_ = false, deleteOpen_ = false;
    bool sceneSwitchPrompt_ = false;
    std::filesystem::path pendingScenePath_;
    bool contentGridView_ = true;
    assets::AssetQuery contentQuery_;
    std::vector<std::string> contentHistory_{std::string()};
    std::size_t contentHistoryIndex_ = 0;
    bool contentSourcesVisible_ = true, contentFocused_ = false, contentRevealFolder_ = true;
    bool contentEngineVisible_ = true;
    float contentSourcesWidth_ = 170.0f, contentThumbnailSize_ = 72.0f;
    std::string pendingContentOpen_, pendingContentMove_, pendingContentMoveFolder_;
    std::string pendingContentReimport_;
    bool pendingReimportChooseSource_ = false;
    assets::AssetId pendingContentCopy_ = 0;
    bool assetDragCancelled_ = false;
    struct ExternalImport {
        std::vector<std::filesystem::path> sources;
        std::string destinationFolder;
        float x = 0, y = 0;
        unsigned sourceViewport = 0;
        int frame = 0;
    };
    std::vector<ExternalImport> externalImports_;
    assets::AssetImportReport importReport_;
    std::string importStatus_;
    bool importReportIsReimport_ = false;
    bool importResultsOpen_ = false, importResultsFocusRequested_ = false, importResultsFocused_ = false;
    // Rebuilt from the asset child every draw; a hidden/collapsed Content panel
    // never retains an eligible rectangle from a previous frame.
    unsigned contentImportWindow_ = 0;
    float contentImportMin_[2]{}, contentImportMax_[2]{};
    // Offscreen material preview: throttled re-render of the draft parameters.
    float materialPreviewAge_ = 1.0f;
    assets::MaterialAsset materialPreviewParams_{};
    bool materialPreviewParamsValid_ = false;
    std::string materialPreviewError_;
    bool assetDetailsOpen_ = false, assetDetailsFocusRequested_ = false, assetDetailsFocused_ = false;
    std::string assetDetailsPath_;
    float assetDetailsAge_ = 1.0f;
    std::string assetDetailsError_;
    bool assetDetailsMeshValid_ = false;
    assets::AssetId assetDetailsMeshId_ = 0;
    assets::MeshGeometryKey assetDetailsMeshKey_;
    std::uint64_t assetDetailsShaderRevision_ = 0;
    std::array<float, 5> assetDetailsMaterialValues_{};
    std::vector<std::pair<assets::AssetId, std::array<float, 9>>> assetDetailsSlotMaterials_;
    bool assetDetailsMaterialGrid_ = false, assetDetailsMaterialTwoSided_ = false;
    bool assetDetailsMaterialCullFront_ = false, assetDetailsMaterialDepthWrite_ = true;
    assets::MaterialDepthTest assetDetailsMaterialDepthTest_ = assets::MaterialDepthTest::Less;
    float materialPreviewYaw_ = 0.65f, materialPreviewPitch_ = 0.18f, materialPreviewDistance_ = 3.0f;
    // Orbit camera for the Asset Details mesh preview; the target is always the
    // mesh bounds centre, so dragging only changes yaw/pitch and the wheel zoom.
    float assetDetailsPreviewYaw_ = 0.65f, assetDetailsPreviewPitch_ = 0.32f, assetDetailsPreviewZoom_ = 1.0f;
    float assetDetailsPreviewYawCached_ = 0.65f, assetDetailsPreviewPitchCached_ = 0.32f, assetDetailsPreviewZoomCached_ = 1.0f;
    bool assetDetailsMeshSlotsDirty_ = false;
    std::string contentError_;
    scene::World world_;
    ViewportInteraction viewport_;
    bool actorPanelFocused_ = false;
    assets::AssetLibrary assets_;
    scene::ActorId selectedActor_ = 0;
    scene::ActorId sceneInspectorActor_ = 0;
    scene::ActorId materialDropOutlineActor_ = 0;
    assets::AssetId selectedMesh_ = 1, selectedMaterial_ = 1, pendingMaterial_ = 0;
    assets::MaterialAsset materialDraft_;
    UndoStack graphUndo_;
    int graphSelectedNode_ = -1;
    unsigned graphGesture_ = 0;
    std::vector<std::string> graphImages_;
    struct GraphHlslDraft {
        std::string code;
        std::array<assets::MaterialInputDeclaration, 3> inputs;
        std::array<std::optional<std::array<float, 4>>, 3> pendingDefaults;
    };
    std::map<int, GraphHlslDraft> graphCodeDrafts_;
    std::string graphDiagnostics_;
    std::string shaderDraft_, shaderSaved_, diagnostics_, status_;
    bool sceneDirty_ = false, materialDraftDirty_ = false;
    std::unordered_set<assets::AssetId> dirtyMaterials_;
    bool closeRequested_ = false, shaderReloadRequested_ = false, sceneReloadRequested_ = false;
    bool openMaterialTab_ = false, openShaderTab_ = false;
    bool materialWindowOpen_ = false, materialWindowFocusRequested_ = false;
    bool materialWindowFocused_ = false;
    rae::GarbageCollector* garbageCollector_ = nullptr;
    std::filesystem::path garbageCollectionSettingsPath_;
    rae::GarbageCollectionSettings garbageCollectionDraft_;
    bool garbageCollectionOpen_ = false, garbageCollectionDraftDirty_ = false;
    // Editor-only selection outline settings window, opened from the UI menu.
    bool outlineSettingsOpen_ = false, outlineSettingsFocused_ = false;
    bool garbageCollectionFocused_ = false;
    project::RenderingSettings projectRenderingDraft_;
    bool projectSettingsOpen_ = false, projectSettingsFocusRequested_ = false;
    bool projectSettingsFocused_ = false, projectSettingsDirty_ = false;
    std::string projectSettingsMessage_;
    bool garbageCollectionRequested_ = false;
    std::uint64_t garbageCollectionRequestCount_ = 0;
    std::string garbageCollectionMessage_;
    EditorDockManager dockManager_;
    EditorCommandRegistry commands_;
    DiagnosticsPanel diagnosticsPanel_;
    UndoStack undo_;
    std::vector<scene::ActorId> selection_;
    struct ActorSnapshot { scene::ActorId id = 0; scene::Transform transform; };
    std::vector<ActorSnapshot> settledSelection_, dragStartTransforms_;
    std::vector<scene::ActorId> dragCopies_, dragSourceSelection_;
    scene::ActorId dragSourcePrimary_ = 0;
    scene::Transform settledTransform_{};
    scene::ActorId settledTransformActor_ = 0;
    scene::Transform detailsBefore_{};
    bool dragging_ = false;
};

// Resolve from --project, working directory, then executable ancestors.
// `engineRootHint` is the running engine; it is used to recover a project whose
// cached engine link no longer resolves (moved project, new machine).
project::ProjectPaths resolveProject(const std::filesystem::path& explicitProject = {},
                                     const std::filesystem::path& engineRootHint = {});

} // namespace rae::editor
