// Uses the same RGBA readback, masks and error metrics as the progressive suite.
// The authored Cornell project stays unchanged; only the in-memory fixture moves.
void runRealtimeGiSmoke(rae::renderer::SceneRenderer& renderer, rae::renderer::SceneSettings settings,
    const rae::scene::World& world, const rae::assets::AssetLibrary& assets,
    const std::filesystem::path& output) {
    using namespace rae::renderer;
    using Quality = GlobalIlluminationQuality;
    using Denoiser = GlobalIlluminationDenoiser;
    using Motion = GlobalIlluminationMotionVectors;
    constexpr unsigned width = 320, height = 192;
    std::filesystem::create_directories(output);
    Json report{{"adapter", renderer.adapterName()}, {"width", width}, {"height", height},
        {"backend", mainRenderBackendKey(renderer.mainBackendSelection().effective)}, {"passed", false}};
    const auto publish = [&] { write(output / "realtime-gi.json", report.dump(2)); };
    const auto initialDispatches = renderer.hardwareRayTracingDispatchCount();
    try {
        std::string error;
        require(renderer.hardwareRayTracingSupported(), "Realtime GI requires DXR. " + renderer.hardwareRayTracingStatus());
        require(renderer.ensureSceneTargetSize(width, height, error), error);
        renderer.setDiagnosticsEnabled(true);
        settings.editorViewport = settings.viewportVisible = true;
        settings.offscreenTarget = settings.rayTracing = false;
        settings.viewportX = settings.viewportY = 0;
        settings.viewportWidth = width;
        settings.viewportHeight = height;
        settings.hardwareRayTracing = settings.hardwareRayTracingShadows = true;
        settings.hardwareRayTracingReflections = false;
        settings.antiAliasing.method = AntiAliasingMethod::Disabled;
        settings.cameraPose.reset();
        settings.cameraLens = {};
        settings.cameraYaw = settings.cameraPitch = 0;
        settings.cameraDistance = 6;
        settings.cameraTarget[0] = settings.cameraTarget[2] = 0;
        settings.cameraTarget[1] = 2;
        settings.exposure = .38f;
        settings.path = RenderPath::Deferred;
        auto fixture = world;
        auto library = assets;
        const auto moving = std::find_if(fixture.actors.begin(), fixture.actors.end(),
            [](const auto& actor) { return actor.name == "Satin sphere"; });
        require(moving != fixture.actors.end() && fixture.environment.areaLight.enabled,
            "Realtime GI requires the Cornell scene with a Satin sphere and a rectangle emitter.");
        const auto greyId = library.createMaterial("Realtime GI moving receiver");
        auto* grey = library.findMaterial(greyId);
        std::fill_n(grey->baseColor, 3, .43f);
        grey->roughness = .72f;
        grey->metallic = 0;
        moving->mesh.materialId = greyId;
        moving->mesh.materialOverrides.clear();
        auto& gi = settings.globalIllumination;
        gi = {};
        gi.method = GlobalIlluminationMethod::PathTracing;
        gi.indirectDiffuse = gi.indirectSpecular = true;
        const auto frame = [&](bool read = true) {
            TraceFrame trace;
            const auto before = renderer.hardwareRayTracingDispatchCount();
            require(renderer.render(settings, fixture, library, error), error);
            if (settings.debugView == 0 || settings.debugView == 11) {
                const auto realtime = gi.mode == GlobalIlluminationMode::Realtime;
                require(renderer.globalIlluminationStatus().effective == gi.method &&
                    renderer.hardwareRayTracingDispatchCount() == before + (realtime ? 2u : 1u),
                    "Expected real DXR trace and matching resolve. " + renderer.hardwareRayTracingStatus());
            }
            auto image = read ? readScene(renderer) : Pixels{};
            if (read) require(image.size() == width * height * 4, "Unexpected GI capture size.");
            require(renderer.present(false, error), error);
            return image;
        };
        const auto capture = [&](unsigned frames) {
            for (unsigned i = 1; i < frames; ++i) frame(false);
            return frame();
        };
        const auto save = [&](const std::string& tag, const Pixels& image) {
            savePixels(output / (tag + ".bmp"), image, width, height);
        };
        const auto median = [](std::vector<double> values) {
            require(values.size() >= 8, "Too few distinct DXR GPU timestamps.");
            std::sort(values.begin(), values.end());
            return values[values.size() / 2];
        };
        settings.debugView = 3;
        const auto normals = frame();
        constexpr float offset = .42f;
        moving->transform.position[0] = offset;
        const auto shiftedNormals = frame();
        moving->transform.position[0] = 0;
        Mask floor(width * height), revealed(width * height);
        for (unsigned i = 0; i < width * height; ++i) {
            const auto index = i * 4;
            floor[i] = normals[index + 1] > 253 && std::abs(int(normals[index]) - 128) < 3 &&
                std::abs(int(normals[index + 2]) - 128) < 3;
            revealed[i] = normals[index + 2] < 244 && shiftedNormals[index + 2] > 253 &&
                std::abs(int(shiftedNormals[index + 1]) - 128) < 3;
        }
        floor = erodeMask(floor, width, height, 2);
        revealed = erodeMask(revealed, width, height, 1);
        report["floorPixels"] = maskCount(floor);
        report["revealedPixels"] = maskCount(revealed);
        require(maskCount(floor) > 500 && maskCount(revealed) > 30,
            "Could not isolate the floor and the wall revealed by the moving sphere.");

        // Lit reference includes path-traced direct lighting. Also compare
        // indirect-only output against a high-sample unfiltered transport pass.
        settings.debugView = 0;
        gi.mode = GlobalIlluminationMode::Progressive;
        gi.maxBounces = 6;
        gi.samplesPerFrame = 16;
        gi.targetSamples = 256;
        const auto progressive = capture(16);
        require(renderer.globalIlluminationStatus().accumulatedSamples == 256, "Incomplete reference.");
        save("progressive-256", progressive);
        gi.mode = GlobalIlluminationMode::Realtime;
        settings.debugView = 11;
        gi.denoiser = Denoiser::Off;
        const auto reference = capture(16);
        save("indirect-256", reference);
        const auto energy = [](const Colour& c) { return c[0] * .2126 + c[1] * .7152 + c[2] * .0722; };
        const auto referenceEnergy = energy(meanColour(reference, floor));
        report["referenceFloorMean"] = referenceEnergy;
        require(referenceEnergy > .015, "No visible indirect light in the reference.");

        for (auto quality : {Quality::Low, Quality::Medium, Quality::High}) {
            const std::string tag = giQualityKey(quality);
            const auto budget = [&] { auto value = gi; value.realtimeQuality = quality; return resolveGiQuality(value); }();
            auto& metrics = report["budgets"][tag];
            metrics["samplesPerFrame"] = budget.samplesPerFrame;
            metrics["history"] = budget.targetSamples;
            metrics["bounces"] = budget.maxBounces;
            const auto measure = [&](bool filtered) {
                gi = budget;
                if (!filtered) {
                    gi.realtimeQuality = Quality::Custom;
                    gi.denoiser = Denoiser::Off;
                }
                settings.debugView = 11;
                renderer.resetGlobalIllumination();
                auto image = capture(24);
                const auto status = renderer.globalIlluminationStatus();
                require(status.effectiveQuality == gi.realtimeQuality && status.accumulatedSamples == budget.targetSamples &&
                    status.reusedTemporalHistory == filtered && !status.usedObjectMotion,
                    "Incorrect quality, sample cap or history at " + tag);
                double delta = 0.0;
                std::uint64_t last = 0;
                std::vector<double> trace, resolve;
                for (unsigned i = 0; i < 12; ++i) {
                    auto next = frame();
                    delta += meanError(image, next, floor);
                    image = std::move(next);
                    const auto timing = renderer.hardwareTransportTiming();
                    if (!timing.frameId || timing.frameId == last || !timing.realtime) continue;
                    require(timing.pathTracing && timing.traceMs > 0 && timing.resolveMs > 0 &&
                        std::abs(timing.gpuMs - (timing.traceMs + timing.resolveMs)) < 1e-6,
                        "Inconsistent DXR trace and resolve timings.");
                    last = timing.frameId;
                    trace.push_back(timing.traceMs);
                    resolve.push_back(timing.resolveMs);
                }
                const std::string variant = filtered ? "reconstructed" : "raw";
                auto& m = metrics[variant];
                m["traceMs"] = median(trace);
                m["resolveMs"] = median(resolve);
                m["frames"] = trace.size();
                m["adjacentMae"] = delta / 12;
                m["floorMae"] = meanError(image, reference, floor);
                m["floorMean"] = energy(meanColour(image, floor));
                save(tag + "-" + variant, image);
                if (filtered) {
                    settings.debugView = 0;
                    const auto lit = frame();
                    m["litMaeVsProgressive"] = meanError(lit, progressive, floor);
                    save(tag + "-lit", lit);
                }
            };
            measure(false);
            measure(true);
            const auto& raw = metrics["raw"];
            const auto& filtered = metrics["reconstructed"];
            const auto ratio = filtered["floorMean"].get<double>() / referenceEnergy;
            require(filtered["adjacentMae"].get<double>() < raw["adjacentMae"].get<double>() * .75 &&
                filtered["floorMae"].get<double>() < raw["floorMae"].get<double>() &&
                ratio > .72 && ratio < 1.25,
                "Reconstruction did not improve stability and floor error with comparable lighting at " + tag);
        }
        // Same input path count and deterministic sequence for both controls.
        settings.debugView = 11;
        gi.realtimeQuality = Quality::Custom;
        gi.samplesPerFrame = 1;
        gi.targetSamples = 24;
        gi.maxBounces = 4;
        gi.denoiseIterations = 2;
        const auto move = [&](Motion motion, const char* tag) {
            gi.motionVectors = motion;
            moving->transform.position[0] = 0;
            renderer.resetGlobalIllumination();
            (void)capture(24);
            const auto before = renderer.globalIlluminationStatus().historyRevision;
            moving->transform.position[0] = offset;
            auto shifted = frame();
            const auto status = renderer.globalIlluminationStatus();
            require(status.historyRevision > before && status.accumulatedSamples == 1 &&
                status.reusedTemporalHistory && status.usedObjectMotion == (motion != Motion::CameraOnly),
                "Object motion did not select the requested reprojection policy.");
            save(std::string(tag) + "-moved", shifted);
            const auto stopped = frame();
            const auto stable = renderer.globalIlluminationStatus();
            require(stable.historyRevision == status.historyRevision && stable.accumulatedSamples == 2 &&
                stable.reusedTemporalHistory && !stable.usedObjectMotion,
                "Stationary geometry kept using the last transform.");
            save(std::string(tag) + "-stopped", stopped);
            return shifted;
        };
        const auto camera = move(Motion::CameraOnly, "camera");
        const auto object = move(Motion::PerObject, "object");
        const auto motionPixels = changedPixels(camera, object, 0);
        report["objectMotionPixels"] = motionPixels;
        report["motionStaticFloorMae"] = meanError(camera, object, floor);
        require(motionPixels > 20 && meanError(camera, object, floor) < .0001,
            "Per-object motion did not preserve the stationary floor or change the moving sphere.");
        const auto settled = capture(30);
        save("object-settled", settled);
        gi.denoiser = Denoiser::Off;
        gi.samplesPerFrame = 16;
        gi.targetSamples = 256;
        const auto shiftedReference = capture(16);
        report["revealFirstMae"] = meanError(object, shiftedReference, revealed);
        report["revealSettledMae"] = meanError(settled, shiftedReference, revealed);
        require(meanError(settled, shiftedReference, revealed) < meanError(object, shiftedReference, revealed),
            "The newly exposed wall did not converge after motion stopped.");

        gi.realtimeQuality = Quality::Medium;
        (void)capture(10);
        settings.cameraYaw += .03f;
        (void)frame();
        require(renderer.globalIlluminationStatus().reusedTemporalHistory &&
            !renderer.globalIlluminationStatus().usedObjectMotion, "Camera movement discarded compatible history.");
        const auto cleanAfter = [&](const char* label, auto change) {
            (void)capture(6);
            change();
            const auto changed = frame();
            require(!renderer.globalIlluminationStatus().reusedTemporalHistory,
                std::string("Incompatible temporal history survived ") + label);
            renderer.resetGlobalIllumination();
            require(changed == frame(), std::string("Stale denoiser or reservoir pixels after ") + label);
            report["cleanReset"].push_back(label);
        };
        cleanAfter("view change", [&] { ++settings.viewId; });
        cleanAfter("orthographic projection", [&] { settings.cameraLens.projection = rae::camera::Projection::Orthographic; });
        settings.cameraYaw += .02f;
        (void)frame();
        require(renderer.globalIlluminationStatus().reusedTemporalHistory, "Orthographic transport did not reproject.");
        cleanAfter("perspective projection", [&] { settings.cameraLens.projection = rae::camera::Projection::Perspective; });
        cleanAfter("light change", [&] { fixture.environment.areaLight.radiance[0] *= .25f; });
        cleanAfter("material edit", [&] { grey->baseColor[1] = .1f; });
        cleanAfter("preset change", [&] { gi.realtimeQuality = Quality::Low; });
        gi.realtimeQuality = Quality::Custom;
        gi.samplesPerFrame = 1;
        gi.targetSamples = 12;
        gi.sampling = GlobalIlluminationSampling::Restir;
        gi.restirCandidates = 4;
        gi.restirDirect = gi.restirIndirect = gi.restirSpatialReuse = true;
        gi.denoiser = Denoiser::TemporalSpatial;
        renderer.resetGlobalIllumination();
        (void)frame();
        require(renderer.globalIlluminationStatus().accumulatedSamples == 4,
            "Indirect reservoir did not advance by the actual path count.");
        (void)frame();
        require(renderer.globalIlluminationStatus().accumulatedSamples == 8 &&
            renderer.globalIlluminationStatus().reusedTemporalHistory, "Reservoir history did not advance.");
        cleanAfter("reservoir light change", [&] { fixture.environment.areaLight.radiance[1] *= .25f; });
        cleanAfter("reservoir candidates", [&] { gi.restirCandidates = 3; });
        cleanAfter("reservoir spatial reuse", [&] { gi.restirSpatialReuse = false; });
        // Both history pairs resize independently of the swap chain. Odd
        // sizes also exercise groups which run past the last valid texel.
        const auto resize = [&](unsigned w, unsigned h) {
            settings.viewportWidth = w;
            settings.viewportHeight = h;
            require(renderer.ensureSceneTargetSize(w, h, error), error);
            (void)frame(false);
            require(!renderer.globalIlluminationStatus().reusedTemporalHistory, "Resize retained old history.");
            (void)frame(false);
            require(renderer.globalIlluminationStatus().reusedTemporalHistory, "Resized history never became valid.");
        };
        resize(width + 29, height + 11);
        resize(width - 21, height - 3);
        resize(width, height);
        report["reallocatedHistory"] = true;
        gi.denoiser = Denoiser::Off;
        (void)capture(3);
        require(renderer.globalIlluminationStatus().reusedTemporalHistory,
            "Indirect reservoir reuse should work independently of temporal denoising.");
        cleanAfter("direct candidates only", [&] { gi.restirIndirect = false; });
        require(renderer.globalIlluminationStatus().accumulatedSamples == 1,
            "Direct candidate count unexpectedly multiplied the number of paths.");
        gi.restirIndirect = true;
        gi.targetSamples = 1;
        const auto single = frame();
        const auto rolling = frame();
        require(renderer.globalIlluminationStatus().accumulatedSamples == 1 &&
            !renderer.globalIlluminationStatus().reusedTemporalHistory && changedPixels(single, rolling) > 100,
            "One-sample history must keep tracing without hidden temporal feedback.");
        report["dispatches"] = renderer.hardwareRayTracingDispatchCount() - initialDispatches;
        report["validationErrors"] = renderer.validationErrorCount();
        require(renderer.validationErrorCount() == 0, "Realtime GI graphics validation failed.");
        report["passed"] = true;
        publish();
    } catch (const std::exception& failure) {
        report["failure"] = failure.what();
        report["validationErrors"] = renderer.validationErrorCount();
        publish();
        throw;
    }
}
