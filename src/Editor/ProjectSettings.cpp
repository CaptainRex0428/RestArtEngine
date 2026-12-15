#include <RestArtEngine/Editor/SceneEditor.h>
#include <RestArtEngine/Editor/ProjectSettingsRules.h>
#include <RestArtEngine/Renderer/RenderFeatures.h>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <cfloat>

namespace rae::editor {
namespace {

bool drawGiMethod(renderer::MainRenderBackend backend, renderer::GlobalIlluminationMethod& method) {
    using enum renderer::GlobalIlluminationMethod;
    struct Option { renderer::GlobalIlluminationMethod method; const char* label; };
    static constexpr std::array options{
        Option{Disabled, "Disabled"}, Option{PathTracing, "Path tracing"},
        Option{ScreenSpace, "Screen space (SSGI)"}, Option{ProbeGrid, "Probe grid (DDGI)"},
        Option{SoftwareWorld, "Software world GI (voxel probes)"}, Option{Hybrid, "Hybrid GI (screen + world)"}
    };
    const char* preview = giMethodLabel(method);
    for (const auto& option : options)
        if (option.method == method) preview = option.label;
    if (!ImGui::BeginCombo("GI method", preview)) return false;
    bool changed = false;
    for (const auto& option : options) {
        ImGui::PushID(static_cast<int>(option.method));
        const bool selected = option.method == method;
        const bool allowed = projectAllowsGiMethod(backend, option.method);
        if (ImGui::Selectable(option.label, selected, allowed ? ImGuiSelectableFlags_None : ImGuiSelectableFlags_Disabled)
            && allowed && !selected) {
            method = option.method;
            changed = true;
        }
        if (!allowed && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Path tracing requires D3D12 or D3D11 + D3D12 ray tracing.");
        if (selected && allowed) ImGui::SetItemDefaultFocus();
        ImGui::PopID();
    }
    ImGui::EndCombo();
    return changed;
}

} // namespace

void SceneEditor::syncProjectSettings(const renderer::SceneSettings& settings) {
    projectRenderingDraft_.hardwareRayTracing = settings.hardwareRayTracing;
    projectRenderingDraft_.hardwareRayTracingReflections = settings.hardwareRayTracingReflections;
    projectRenderingDraft_.hardwareRayTracingShadows = settings.hardwareRayTracingShadows;
    projectRenderingDraft_.globalIllumination = settings.globalIllumination;
    projectRenderingDraft_.antiAliasing = settings.antiAliasing;
    projectSettingsDirty_ = projectRenderingDraft_ != project_.rendering;
}

bool SceneEditor::saveProjectSettings() {
    std::string error;
    if (!project::saveProjectRenderingSettings(project_.manifest, projectRenderingDraft_, error)) {
        projectSettingsMessage_ = "Save failed: " + error;
        status_ = projectSettingsMessage_;
        return false;
    }
    project_.rendering = projectRenderingDraft_;
    projectSettingsDirty_ = false;
    projectSettingsMessage_ = "Project settings saved.";
    return true;
}

void SceneEditor::drawProjectMenu() {
    if (!ImGui::BeginMenu("Project")) return;
    if (ImGui::MenuItem("Project Settings...", nullptr, projectSettingsOpen_)) showProjectSettings();
    ImGui::EndMenu();
}

void SceneEditor::drawProjectSettings(renderer::SceneSettings& settings, renderer::SceneRenderer& renderer) {
    projectSettingsFocused_ = false;
    if (!projectSettingsOpen_) return;
    const auto* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(720, 540), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(560, 390), ImVec2(FLT_MAX, FLT_MAX));
    if (projectSettingsFocusRequested_) {
        ImGui::SetNextWindowFocus();
        projectSettingsFocusRequested_ = false;
    }
    const auto flags = projectSettingsDirty_ ? ImGuiWindowFlags_UnsavedDocument : ImGuiWindowFlags_None;
    const bool visible = ImGui::Begin("Project Settings", &projectSettingsOpen_, flags);
    projectSettingsFocused_ = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (visible) {
        ImGui::TextUnformatted(project_.name.c_str());
        ImGui::TextWrapped("Supported rendering changes update immediately. Backend changes require saving and restarting the editor.");
        ImGui::Separator();

        const bool startupNotice = projectRestartNotice(projectRenderingDraft_, project_.rendering,
            renderer.mainBackendSelection().requested) != ProjectRestartNotice::None;
        const float footerHeight = ImGui::GetFrameHeightWithSpacing() +
            ImGui::GetTextLineHeightWithSpacing() * (startupNotice ? 6.0f : 2.0f);
        const float contentHeight = std::max(100.0f, ImGui::GetContentRegionAvail().y - footerHeight);
        ImGui::BeginChild("ProjectSettingsNavigation", ImVec2(135, contentHeight), ImGuiChildFlags_Borders);
        ImGui::TextDisabled("Categories");
        ImGui::Selectable("Rendering", true);
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("ProjectSettingsContent", ImVec2(0, contentHeight), ImGuiChildFlags_Borders);
        ImGui::SeparatorText("Rendering");
        ImGui::TextWrapped("Configure project rendering features independently of the current device.");
        ImGui::Spacing();
        bool changed = false;
        const auto applyEdit = [&](ProjectRenderingEdit edit) {
            syncProjectSettings(settings);
            applyProjectRenderingEdit(projectRenderingDraft_, edit);
            settings.hardwareRayTracing = projectRenderingDraft_.hardwareRayTracing;
            settings.hardwareRayTracingReflections = projectRenderingDraft_.hardwareRayTracingReflections;
            settings.hardwareRayTracingShadows = projectRenderingDraft_.hardwareRayTracingShadows;
            settings.globalIllumination = projectRenderingDraft_.globalIllumination;
            const auto& edited = settings.globalIllumination;
            if ((settings.debugView == 12 && !renderer::isProbeGi(edited.method)) ||
                (settings.debugView == 11 && (edited.method == renderer::GlobalIlluminationMethod::Disabled ||
                    (edited.method == renderer::GlobalIlluminationMethod::PathTracing &&
                     edited.mode == renderer::GlobalIlluminationMode::Progressive))))
                settings.debugView = 0;
            if (settings.hardwareRayTracing || projectRenderingDraft_.backendPreference == renderer::MainRenderBackend::D3D12)
                settings.rayTracing = false;
            changed = true;
        };
        int backend = static_cast<int>(projectRenderingDraft_.backendPreference);
        ImGui::TextUnformatted("Main backend (next launch)");
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##MainBackend", &backend,
            "D3D11 + D3D12 ray tracing\0Auto\0D3D11 (strict)\0D3D12 (native DXR)\0")) {
            projectRenderingDraft_.backendPreference = static_cast<renderer::MainRenderBackend>(backend);
            applyEdit(ProjectRenderingEdit::Backend);
        }
        const bool fallbackEditable = projectRenderingControls(projectRenderingDraft_).fallback;
        bool fallback = fallbackEditable && projectRenderingDraft_.allowFallbackToD3D11;
        ImGui::BeginDisabled(!fallbackEditable);
        if (ImGui::Checkbox("Allow fallback to D3D11", &fallback)) {
            projectRenderingDraft_.allowFallbackToD3D11 = fallback;
            changed = true;
        }
        ImGui::EndDisabled();
        if (!fallbackEditable) ImGui::TextDisabled("Fallback applies only to the native D3D12 backend.");
        const auto& activeBackend = renderer.mainBackendSelection();
        ImGui::Text("Current main backend: %s", renderer.mainBackendReady()
            ? renderer::mainRenderBackendKey(activeBackend.effective) : "Not initialized");
        ImGui::Text("This launch requested: %s", renderer::mainRenderBackendKey(activeBackend.requested.preference));
        ImGui::TextWrapped("%s", activeBackend.reason);
        if (!renderer.backendInitializationError().empty())
            ImGui::TextWrapped("D3D12 initialization failed: %s", renderer.backendInitializationError().c_str());
        if (activeBackend.fallback)
            ImGui::TextWrapped("This session fell back to strict D3D11. Saved DXR requests are retained.");
        ImGui::Spacing();
        ImGui::SeparatorText("Anti-aliasing");
        int aaMethod = static_cast<int>(settings.antiAliasing.method);
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##AntiAliasingMethod", &aaMethod, "Off\0FXAA\0TAA\0")) {
            settings.antiAliasing.method = static_cast<renderer::AntiAliasingMethod>(aaMethod);
            changed = true;
        }
        ImGui::TextWrapped("FXAA smooths edges in the current image. TAA combines jittered frames for steadier subpixel detail.");
        if (settings.antiAliasing.method == renderer::AntiAliasingMethod::TAA) {
            ImGui::TextUnformatted("Current frame weight");
            ImGui::SetNextItemWidth(-FLT_MIN);
            changed |= ImGui::SliderFloat("##TemporalCurrentWeight", &settings.antiAliasing.temporalCurrentWeight,
                .02f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::TextWrapped("Lower weights favor a stable image; higher weights respond faster to motion and lighting changes.");
        }
        const auto aaStatus = renderer.antiAliasingStatus();
        ImGui::Text("Requested: %s", renderer::antiAliasingMethodName(settings.antiAliasing.method));
        ImGui::Text("Effective: %s", renderer::antiAliasingMethodName(aaStatus.effective));
        if (aaStatus.effective == renderer::AntiAliasingMethod::TAA)
            ImGui::Text("History: %u frames", aaStatus.accumulatedFrames);
        if (!aaStatus.reason.empty()) ImGui::TextWrapped("%s", aaStatus.reason.c_str());
        ImGui::Spacing();
        const bool hardwareEditable = projectRenderingControls(projectRenderingDraft_).hardware;
        if (!hardwareEditable)
            ImGui::TextWrapped("Auto and strict D3D11 cannot run DXR or path tracing. These controls are disabled for the selected next-launch backend.");
        else if (!activeBackend.allowD3D12Bridge && activeBackend.effective != renderer::MainRenderBackend::D3D12)
            ImGui::TextWrapped("This session uses strict D3D11. DXR requests can take effect on a capable device after launch with the selected backend.");
        else if (!renderer.hardwareRayTracingSupported())
            ImGui::TextWrapped("DXR is unavailable on the active adapter. Raster GI remains available in Deferred.");
        ImGui::Spacing();
        ImGui::SeparatorText("Lighting features");
        auto& gi = settings.globalIllumination;
        bool hardware = settings.hardwareRayTracing;
        ImGui::BeginDisabled(!hardwareEditable);
        if (ImGui::Checkbox("Hardware ray tracing", &hardware)) {
            settings.hardwareRayTracing = hardware;
            applyEdit(ProjectRenderingEdit::HardwareRayTracing);
        }
        ImGui::EndDisabled();
        const bool realtimePathGi = gi.method == renderer::GlobalIlluminationMethod::PathTracing &&
            gi.mode == renderer::GlobalIlluminationMode::Realtime;
        const bool rasterGi = renderer::isScreenTraceGi(gi.method) ||
            renderer::isProbeGi(gi.method);
        const auto controls = projectRenderingControls(projectRenderingDraft_);
        bool reflections = hardware && settings.hardwareRayTracingReflections;
        ImGui::BeginDisabled(!controls.reflections);
        if (ImGui::Checkbox("Ray-traced reflections", &reflections)) {
            settings.hardwareRayTracingReflections = reflections;
            changed = true;
        }
        ImGui::EndDisabled();
        bool shadows = hardware && settings.hardwareRayTracingShadows;
        ImGui::BeginDisabled(!controls.shadows);
        if (ImGui::Checkbox("Ray-traced shadows", &shadows)) {
            settings.hardwareRayTracingShadows = shadows;
            changed = true;
        }
        if (rasterGi && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Controls DXR probe shadows in DDGI. Reflection hits use scene visibility independently.");
        ImGui::EndDisabled();
        if (rasterGi && gi.indirectSpecular)
            ImGui::TextWrapped("DXR traces reflections against scene geometry. With DXR reflections off, metals can still reflect off-screen primitives or voxelized geometry.");
        if (hardware && rasterGi && !gi.indirectSpecular)
            ImGui::TextWrapped("Enable indirect specular to use your reflection preference.");
        if (realtimePathGi)
            ImGui::TextWrapped("Realtime path tracing uses the selected Forward or Deferred direct-light shadows.");

        ImGui::Spacing();
        ImGui::SeparatorText("Global illumination");
        if (drawGiMethod(projectRenderingDraft_.backendPreference, gi.method))
            applyEdit(ProjectRenderingEdit::GiMethod);
        if (!hardwareEditable)
            ImGui::TextWrapped("Path tracing requires D3D12 or D3D11 + D3D12 ray tracing. Raster GI is available in Deferred.");
        const bool ssgiRequested = renderer::isScreenTraceGi(gi.method);
        const bool ddgiRequested = renderer::isProbeGi(gi.method);
        const bool pathRequested = gi.method == renderer::GlobalIlluminationMethod::PathTracing;
        const auto giStatus = renderer.globalIlluminationStatus();
        const bool pathEffective = giStatus.effective == renderer::GlobalIlluminationMethod::PathTracing;
        const bool rasterGiEffective = renderer::isScreenTraceGi(giStatus.effective) ||
            renderer::isProbeGi(giStatus.effective);
        if (gi.method != renderer::GlobalIlluminationMethod::Disabled) {
            const bool active = giStatus.effective != renderer::GlobalIlluminationMethod::Disabled;
            ImGui::TextWrapped("Active in last scene frame: %s", active ? giExecutionLabel(giStatus) : "Inactive");
            if (rasterGiEffective) {
                if (hasActiveRasterGiQuality(giStatus))
                    ImGui::Text("Active quality: %s", giQualityLabel(giStatus.effectiveQuality));
                ImGui::Text("Scene reflections: %s", rasterReflectionLabel(giStatus));
            }
            if (!giStatus.reason.empty()) ImGui::TextWrapped("%s", giStatus.reason.c_str());
        }
        if (ssgiRequested || ddgiRequested) {
            if (settings.path != renderer::RenderPath::Deferred && ImGui::SmallButton("Use Deferred"))
                settings.path = renderer::RenderPath::Deferred;
            ImGui::TextUnformatted("Viewport output");
            ImGui::RadioButton("Lit", &settings.debugView, 0);
            ImGui::SameLine();
            ImGui::RadioButton("GI indirect", &settings.debugView, 11);
            if (ddgiRequested) {
                ImGui::SameLine();
                ImGui::RadioButton("GI probes", &settings.debugView, 12);
            }
            if (settings.debugView == 11) {
                ImGui::Combo("Indirect view EV", &settings.giDebugExposureEv, "0 EV\0+1 EV\0+2 EV\0+3 EV\0+4 EV\0");
                ImGui::SetItemTooltip("Brighten the isolated indirect-light view. Lit output and project lighting are unchanged.");
            }
        }
        const auto qualityControl = [&changed](const char* label, renderer::GlobalIlluminationQuality& quality) {
            int selected = static_cast<int>(quality);
            if (ImGui::Combo(label, &selected, "Custom\0Low\0Medium\0High\0")) {
                quality = static_cast<renderer::GlobalIlluminationQuality>(selected);
                changed = true;
            }
        };
        const auto countSlider = [&changed](const char* label, std::uint32_t& value, std::uint32_t maximum,
                                          std::uint32_t minimum = 1u) {
            int edited = static_cast<int>(std::clamp(value, minimum, maximum));
            if (ImGui::SliderInt(label, &edited, static_cast<int>(minimum), static_cast<int>(maximum),
                    "%d", ImGuiSliderFlags_AlwaysClamp)) {
                value = static_cast<std::uint32_t>(edited);
                changed = true;
            }
        };
        if (gi.method == renderer::GlobalIlluminationMethod::Disabled)
            ImGui::TextWrapped("GI is disabled. Hardware preview has no diffuse color bleeding.");
        if (ssgiRequested) {
            const bool hybrid = gi.method == renderer::GlobalIlluminationMethod::Hybrid;
            ImGui::TextWrapped("%s", hybrid
                ? "Near hits use the visible surface. Off-screen rays continue through a world-space lighting cache. Shares the SSGI trace budget."
                : "SSGI gathers bounced light from visible surfaces in Deferred.");
            qualityControl(hybrid ? "Hybrid quality" : "SSGI quality", gi.screenSpaceQuality);
            const auto budget = renderer::resolveGiQuality(gi);
            if (gi.screenSpaceQuality == renderer::GlobalIlluminationQuality::Custom) {
                countSlider("SSGI diffuse rays", gi.screenSpaceRayCount, renderer::kGiMaxScreenSpaceRays);
                countSlider("SSGI steps", gi.screenSpaceSteps, renderer::kGiMaxScreenSpaceSteps);
            } else {
                ImGui::TextWrapped("Trace budget: %u diffuse rays per sample, up to %u steps per ray.",
                    budget.screenSpaceRayCount, budget.screenSpaceSteps);
            }
            changed |= ImGui::SliderFloat("SSGI radius", &gi.screenSpaceRadius, 0.05f, 20.0f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
            changed |= ImGui::SliderFloat("SSGI thickness", &gi.screenSpaceThickness, 0.01f, 2.0f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
        }
        if (ddgiRequested) {
            const bool worldProbes = gi.method == renderer::GlobalIlluminationMethod::SoftwareWorld;
            if (worldProbes) ImGui::TextWrapped("World-space probes trace voxelized scene geometry, including off-screen surfaces. Moving a light updates indirect diffuse in Deferred.");
            else ImGui::TextWrapped("DDGI gathers diffuse bounce light in Deferred. DXR probes trace scene geometry. Screen-space probes sample surfaces visible to the camera.");
            qualityControl(worldProbes ? "World probe quality" : "DDGI quality", gi.probeQuality);
            const auto budget = renderer::resolveGiQuality(gi);
            if (gi.probeQuality == renderer::GlobalIlluminationQuality::Custom) {
                countSlider("Probe rays", gi.probeRayCount, renderer::kGiMaxProbeRays);
                if (!worldProbes) countSlider("Screen-space probe steps", gi.probeScreenSpaceSteps, renderer::kGiMaxProbeScreenSpaceSteps);
                int shOrder = gi.probeShOrder > 1 ? 1 : 0;
                if (ImGui::Combo("Probe SH order", &shOrder, "SH-L1 (4 coefficients)\0SH-L2 (9 coefficients)\0")) {
                    gi.probeShOrder = static_cast<std::uint32_t>(shOrder + 1);
                    changed = true;
                }
                countSlider("Probe grid X", gi.probeGridX, renderer::kGiMaxProbeGridAxis, 2);
                countSlider("Probe grid Y", gi.probeGridY, renderer::kGiMaxProbeGridAxis, 2);
                countSlider("Probe grid Z", gi.probeGridZ, renderer::kGiMaxProbeGridAxis, 2);
            } else if (worldProbes) {
                ImGui::TextWrapped("%u x %u x %u grid, %u world-space rays per probe, SH-L%u.",
                    budget.probeGridX, budget.probeGridY, budget.probeGridZ, budget.probeRayCount, budget.probeShOrder);
            } else {
                ImGui::TextWrapped("%u x %u x %u grid, %u rays per probe, SH-L%u. Up to %u steps per screen-space ray.",
                    budget.probeGridX, budget.probeGridY, budget.probeGridZ, budget.probeRayCount,
                    budget.probeShOrder, budget.probeScreenSpaceSteps);
            }
            changed |= ImGui::Checkbox("Auto-fit probe grid to scene", &gi.probeAutoFit);
            ImGui::BeginDisabled(gi.probeAutoFit);
            changed |= ImGui::SliderFloat("Probe spacing", &gi.probeSpacing, 0.1f,
                renderer::kGiMaxProbeSpacing, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
            ImGui::EndDisabled();
            changed |= ImGui::SliderFloat("Probe hysteresis", &gi.probeHysteresis, 0.0f, 1.0f,
                "%.2f", ImGuiSliderFlags_AlwaysClamp);
        }
        if (pathRequested) {
            int mode = static_cast<int>(gi.mode);
            ImGui::BeginDisabled(!hardwareEditable);
            if (ImGui::Combo("GI mode", &mode, "Progressive accumulation\0Realtime\0")) {
                gi.mode = static_cast<renderer::GlobalIlluminationMode>(mode);
                applyEdit(ProjectRenderingEdit::GiMode);
            }
            ImGui::EndDisabled();
        }
        if (gi.method != renderer::GlobalIlluminationMethod::Disabled) {
            changed |= ImGui::Checkbox("Indirect diffuse (color bleeding)", &gi.indirectDiffuse);
            ImGui::BeginDisabled(!gi.indirectDiffuse);
            ImGui::TextUnformatted("Indirect diffuse intensity");
            ImGui::SetNextItemWidth(-FLT_MIN);
            changed |= ImGui::SliderFloat("##IndirectDiffuseIntensity", &gi.indirectDiffuseIntensity,
                0.0f, renderer::kGiMaxIndirectDiffuseIntensity, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Values above 1x amplify diffuse color bleeding.");
            ImGui::EndDisabled();
            if (!gi.indirectDiffuse)
                ImGui::TextWrapped("Indirect diffuse is off. Diffuse color bleeding is disabled at the receiving surface.");
            changed |= ImGui::Checkbox("Indirect specular (reflections)", &gi.indirectSpecular);
            if (ddgiRequested && gi.indirectSpecular &&
                (!hardware || !settings.hardwareRayTracingReflections || giStatus.usesScreenSpaceReflections)) {
                changed |= ImGui::SliderFloat("SSR distance", &gi.screenSpaceRadius, 0.05f, 20.0f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
                countSlider("SSR steps", gi.screenSpaceSteps, renderer::kGiMaxScreenSpaceSteps);
                changed |= ImGui::SliderFloat("SSR thickness", &gi.screenSpaceThickness, 0.01f, 2.0f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
            }
        }
        const bool realtimeRequested = gi.mode == renderer::GlobalIlluminationMode::Realtime;
        if (pathRequested && realtimeRequested) {
            ImGui::BeginDisabled(!hardwareEditable);
            qualityControl("Realtime quality", gi.realtimeQuality);
            ImGui::EndDisabled();
        }
        const bool preset = pathRequested && realtimeRequested &&
            gi.realtimeQuality != renderer::GlobalIlluminationQuality::Custom;
        if (preset) {
            const auto budget = renderer::resolveGiQuality(gi);
            ImGui::TextWrapped("%u samples per frame, %u history samples, %u bounces, %u spatial iterations.",
                budget.samplesPerFrame, budget.targetSamples, budget.maxBounces, budget.denoiseIterations);
            ImGui::TextWrapped("Uniform sampling with temporal and spatial denoising. Choose Custom to edit the saved budget and sampling options.");
        }
        if (pathRequested && !preset) {
            ImGui::BeginDisabled(!hardwareEditable);
            const bool reservoirPaths = realtimeRequested &&
                gi.sampling == renderer::GlobalIlluminationSampling::Restir && gi.restirIndirect;
            ImGui::BeginDisabled(reservoirPaths);
            countSlider("Samples per frame", gi.samplesPerFrame, renderer::kGiMaxSamplesPerFrame);
            ImGui::EndDisabled();
            if (reservoirPaths)
                ImGui::TextWrapped("Tracing %u paths per frame from reservoir candidates.",
                    std::min(gi.restirCandidates, gi.targetSamples));
            countSlider(realtimeRequested ? "History samples" : "Target samples", gi.targetSamples,
                renderer::kGiMaxTargetSamples);
            countSlider("Max bounces", gi.maxBounces, renderer::kGiMaxBounces);
            ImGui::EndDisabled();
        }
        if (pathRequested && realtimeRequested && !preset) {
            ImGui::BeginDisabled(!hardwareEditable);
            int sampling = static_cast<int>(gi.sampling);
            if (ImGui::Combo("Sampling", &sampling, "Uniform (all lights)\0ReSTIR reservoirs\0")) {
                gi.sampling = static_cast<renderer::GlobalIlluminationSampling>(sampling);
                changed = true;
            }
            if (gi.sampling == renderer::GlobalIlluminationSampling::Restir) {
                countSlider("Reservoir candidates", gi.restirCandidates, renderer::kGiMaxRestirCandidates);
                changed |= ImGui::Checkbox("ReSTIR direct", &gi.restirDirect);
                changed |= ImGui::Checkbox("ReSTIR indirect", &gi.restirIndirect);
                ImGui::BeginDisabled(!gi.restirIndirect || gi.targetSamples <= gi.restirCandidates);
                changed |= ImGui::Checkbox("ReSTIR spatial reuse", &gi.restirSpatialReuse);
                ImGui::EndDisabled();
            }
            int denoiser = static_cast<int>(gi.denoiser);
            if (ImGui::Combo("Denoiser", &denoiser, "Off\0Spatial (5x5)\0Temporal + spatial\0")) {
                gi.denoiser = static_cast<renderer::GlobalIlluminationDenoiser>(denoiser);
                changed = true;
            }
            int motionVectors = static_cast<int>(gi.motionVectors);
            const bool reservoirPaths = gi.sampling == renderer::GlobalIlluminationSampling::Restir && gi.restirIndirect;
            const bool noHistory = gi.targetSamples <= (reservoirPaths ? gi.restirCandidates : gi.samplesPerFrame);
            ImGui::BeginDisabled(noHistory ||
                (!reservoirPaths && gi.denoiser != renderer::GlobalIlluminationDenoiser::TemporalSpatial));
            if (ImGui::Combo("Motion vectors", &motionVectors, "Camera only\0Per object\0Automatic\0")) {
                gi.motionVectors = static_cast<renderer::GlobalIlluminationMotionVectors>(motionVectors);
                changed = true;
            }
            ImGui::EndDisabled();
            ImGui::BeginDisabled(gi.denoiser == renderer::GlobalIlluminationDenoiser::Off);
            countSlider("Denoise iterations", gi.denoiseIterations, renderer::kGiMaxDenoiseIterations);
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            ImGui::TextWrapped("Realtime GI updates continuously. Its history settings control how quickly the lighting responds to changes.");
            if (noHistory)
                ImGui::TextWrapped("History fits only one batch. Increase history samples to reuse previous frames.");
        }
        if (pathRequested && pathEffective) {
            const auto target = std::max(1u, giStatus.targetSamples);
            const auto progress = std::min(giStatus.accumulatedSamples, target);
            if (giStatus.effectiveMode == renderer::GlobalIlluminationMode::Realtime) {
                ImGui::TextUnformatted("GI effective mode: Realtime (continuous updates)");
                ImGui::Text("Active quality: %s", giQualityLabel(giStatus.effectiveQuality));
                ImGui::Text("History: %u / %u samples", progress, target);
            } else {
                ImGui::TextUnformatted("GI effective mode: Progressive accumulation");
                const std::string label = std::to_string(progress) + " / " + std::to_string(target) + " samples";
                ImGui::ProgressBar(static_cast<float>(progress) / static_cast<float>(target), ImVec2(-FLT_MIN, 0), label.c_str());
            }
        }
        if (pathRequested && pathEffective && giStatus.effectiveMode == renderer::GlobalIlluminationMode::Realtime) {
            const char* denoiser = giStatus.effectiveDenoiser == renderer::GlobalIlluminationDenoiser::TemporalSpatial
                ? "Temporal + spatial" : giStatus.effectiveDenoiser == renderer::GlobalIlluminationDenoiser::Spatial
                    ? "Spatial (5x5)" : "Off";
            const char* motion = giStatus.effectiveMotionVectors == renderer::GlobalIlluminationMotionVectors::PerObject
                ? "Per object" : giStatus.effectiveMotionVectors == renderer::GlobalIlluminationMotionVectors::CameraOnly
                    ? "Camera only" : "Automatic";
            ImGui::Text("GI denoiser: %s", denoiser);
            if (giStatus.effectiveDenoiser == renderer::GlobalIlluminationDenoiser::TemporalSpatial) {
                ImGui::Text("GI motion vectors: %s", motion);
                ImGui::Text("Reprojection: %s", !giStatus.reusedTemporalHistory ? "New history" :
                    giStatus.usedObjectMotion ? "Camera + object transforms" : "Camera");
            }
        }
        if (gi.method != renderer::GlobalIlluminationMethod::Disabled) {
            ImGui::BeginDisabled(!pathEffective && !rasterGiEffective);
            const char* resetLabel = pathRequested ? "Restart accumulation" : "Reset GI history";
            if (ImGui::Button(resetLabel)) renderer.resetGlobalIllumination();
            ImGui::EndDisabled();
        }
        if (changed) {
            syncProjectSettings(settings);
            projectSettingsMessage_.clear();
        }
        ImGui::Spacing();
        ImGui::SeparatorText("Device status");
        ImGui::Text("DXR support in this session: %s", renderer.hardwareRayTracingSupported() ? "Available" : "Unavailable");
        ImGui::Text("DXR request: %s", settings.hardwareRayTracing ? "Enabled" : "Disabled");
        ImGui::TextUnformatted("Last scene frame");
        for (auto feature : {renderer::RenderFeature::HardwareRayTracing, renderer::RenderFeature::HardwareReflections,
                 renderer::RenderFeature::HardwareShadows}) {
            const auto& status = renderer.renderFeatures().at(feature);
            ImGui::TextWrapped("%s: %s", renderer::toString(feature), renderer::toString(status.state));
            if (!status.reason.empty() && (feature == renderer::RenderFeature::HardwareRayTracing ||
                    renderer.hardwareRayTracingActive()))
                ImGui::TextWrapped("%s", status.reason.c_str());
        }
        if (settings.hardwareRayTracing || renderer.hardwareRayTracingActive())
            ImGui::TextWrapped("%s", renderer.hardwareRayTracingStatus().c_str());
        ImGui::Spacing();
        ImGui::SeparatorText("Compatibility preview");
        const bool analyticEditable = !settings.hardwareRayTracing &&
            projectRenderingDraft_.backendPreference != renderer::MainRenderBackend::D3D12 &&
            activeBackend.effective != renderer::MainRenderBackend::D3D12;
        bool analytic = analyticEditable && settings.rayTracing;
        ImGui::BeginDisabled(!analyticEditable);
        if (ImGui::Checkbox("Analytic reflections (D3D11)", &analytic)) settings.rayTracing = analytic;
        ImGui::EndDisabled();
        ImGui::TextWrapped("Session-only D3D11 analytic tracing. Enabling hardware tracing clears this competing option.");
        ImGui::EndChild();

        ImGui::Separator();
        const auto restart = projectRestartNotice(projectRenderingDraft_, project_.rendering,
            renderer.mainBackendSelection().requested);
        if (restart == ProjectRestartNotice::SaveAndRestart)
            ImGui::TextWrapped("Restart required: save project settings, then restart the editor.");
        else if (restart == ProjectRestartNotice::Restart)
            ImGui::TextWrapped("Restart required: settings are saved. Restart the editor to apply the startup configuration.");
        else if (restart == ProjectRestartNotice::SaveToCancelRestart)
            ImGui::TextWrapped("Save to cancel restart: the saved startup configuration still differs from this session.");
        if (restart != ProjectRestartNotice::None)
            ImGui::TextWrapped("Launch without backend command-line overrides to use the saved project configuration.");
        ImGui::BeginDisabled(!projectSettingsDirty_);
        if (ImGui::Button("Save project settings")) saveProjectSettings();
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextDisabled("%s", projectSettingsDirty_ ? "Unsaved changes" : "Saved with project");
        if (!projectSettingsMessage_.empty()) ImGui::TextWrapped("%s", projectSettingsMessage_.c_str());
    }
    ImGui::End();
}

} // namespace rae::editor
