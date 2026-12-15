// A red card behind the eye is lit from the mirror side. The mirror receives
// no direct light and the sky is black, so the progressive Lit image and the
// raster indirect pass measure the same bounce, including missed rays.
void runMetalReflectionSmoke(rae::renderer::SceneRenderer& renderer, bool testHardware,
    const std::filesystem::path& output) {
    using namespace rae;
    using namespace rae::renderer;
    using Method = GlobalIlluminationMethod;
    constexpr unsigned width = 224, height = 144;
    constexpr unsigned samples = 256;
    std::filesystem::create_directories(output);
    Json report{{"adapter", renderer.adapterName()}, {"width", width}, {"height", height},
        {"backend", mainRenderBackendKey(renderer.mainBackendSelection().effective)}, {"passed", false}};
    const auto publish = [&] { write(output / "metal-reflections.json", report.dump(2)); };
    const auto initialDispatches = renderer.hardwareRayTracingDispatchCount();
    try {
        std::string error;
        if (testHardware) require(renderer.hardwareRayTracingSupported(),
            "Metal reflection reference requires DXR. " + renderer.hardwareRayTracingStatus());
        require(renderer.ensureSceneTargetSize(width, height, error), error);
        renderer.setDiagnosticsEnabled(true);
        SceneSettings settings;
        settings.editorViewport = true;
        settings.viewportWidth = width;
        settings.viewportHeight = height;
        settings.hardwareRayTracingShadows = false;
        settings.cameraYaw = settings.cameraPitch = settings.cameraTarget[1] = 0;
        settings.cameraDistance = 2.5f;
        settings.cameraLens.verticalFovDegrees = 48;
        settings.exposure = .6f;
        auto& gi = settings.globalIllumination;
        gi.indirectDiffuse = false;
        gi.indirectSpecular = true;
        gi.samplesPerFrame = 16;
        gi.targetSamples = samples;
        gi.maxBounces = 2;
        gi.denoiser = GlobalIlluminationDenoiser::Off;
        assets::AssetLibrary library;
        library.createDefaults();
        const auto metalId = library.createMaterial("Reflection test metal");
        const auto cardId = library.createMaterial("Reflection test card");
        auto& metal = *library.findMaterial(metalId);
        auto& card = *library.findMaterial(cardId);
        metal.grid = card.grid = false;
        std::fill_n(metal.baseColor, 3, .9f);
        metal.metallic = 1;
        card.baseColor[0] = .8f;
        card.baseColor[1] = card.baseColor[2] = .025f;
        card.roughness = 1;
        card.metallic = 0;
        scene::World world;
        world.blackBackground = true;
        world.environment.overrideLighting = true;
        world.environment.environmentIntensity = world.environment.directionalIntensity = 0;
        const auto receiver = world.createActor("Mirror", 2, metalId);
        world.findActor(receiver)->transform.rotation[0] = 90;
        const auto donor = world.createActor("Off-camera card", 2, cardId);
        auto& transform = world.findActor(donor)->transform;
        transform.rotation[0] = -90;
        transform.position[0] = .32f;
        transform.position[2] = 3.2f;
        transform.scale[0] = .06f;
        transform.scale[2] = .045f;
        const auto light = world.createLight("Card light", scene::LightType::Directional);
        world.findActor(light)->transform.rotation[1] = 180;
        world.findActor(light)->light->castShadows = false;
        world.findActor(light)->light->intensity = 4;
        const auto frame = [&](bool read = false) {
            TraceFrame trace;
            const auto dispatches = renderer.hardwareRayTracingDispatchCount();
            require(renderer.render(settings, world, library, error), error);
            const auto status = renderer.globalIlluminationStatus();
            require(status.effective == gi.method, "Unexpected GI method. " + status.reason);
            if (gi.method == Method::ScreenSpace) {
                require(settings.hardwareRayTracing ? status.usesHardwareReflections :
                    status.usesScreenSpaceReflections && status.softwareReflectionGeometry == SoftwareReflectionGeometry::Primitives,
                    "Unexpected reflection path. " + status.reason);
            }
            const auto expected = settings.hardwareRayTracing ? 1u : 0u;
            require(renderer.hardwareRayTracingDispatchCount() == dispatches + expected, "Wrong DXR dispatch count.");
            auto image = read ? readSceneRegion(renderer, settings.viewportX, settings.viewportY,
                settings.viewportWidth, settings.viewportHeight) : Pixels{};
            require(renderer.present(false, error), error);
            return image;
        };
        const Mask all(width * height, 1);
        const auto metrics = [&](const Pixels& image) {
            double sum = 0, x = 0, y = 0;
            unsigned bright = 0, penumbra = 0;
            for (unsigned i = 0; i < width * height; ++i) {
                const auto red = image[4 * i];
                bright += red >= 128;
                penumbra += red >= 16 && red < 128;
                sum += red;
                x += red * (i % width);
                y += red * (i / width);
            }
            require(sum > 1000, "No coloured reflection was visible.");
            return Json{{"bright", bright}, {"penumbra", penumbra}, {"centerX", x / sum}, {"centerY", y / sum},
                {"mean", meanColour(image, all)}, {"radiance", reconstructedRadianceMean(image, all)}};
        };
        const auto time = [&](Json& row, bool hardware) {
            std::map<std::string, std::vector<double>> times;
            std::uint64_t last = 0, lastRay = 0;
            for (unsigned i = 0; i < 26; ++i) {
                frame();
                if (i < 8) continue;
                const auto& t = renderer.diagnosticsFrame();
                if (t.gpuStatus == GpuTimingStatus::Ready && t.gpuFrameId > last) {
                    times["frame"].push_back(t.gpuTotalMs);
                    for (const auto& pass : t.gpuPasses) times[pass.name].push_back(pass.gpuMs);
                    last = t.gpuFrameId;
                }
                const auto ray = renderer.hardwareTransportTiming();
                if (hardware && ray.reflectionOnly && ray.frameId > lastRay && ray.gpuMs > 0) {
                    times["dxr"].push_back(ray.gpuMs);
                    lastRay = ray.frameId;
                }
            }
            require(times["frame"].size() >= 8 && (!hardware || times["dxr"].size() >= 8),
                "Missing reflection GPU timestamps.");
            for (auto& [name, values] : times) {
                std::sort(values.begin(), values.end());
                row["medianMs"][name] = values[values.size() / 2];
            }
        };
        std::map<std::string, Pixels> previous;
        std::map<std::string, double> center;
        for (unsigned level : {45u, 80u, 120u, 155u, 165u, 245u, 255u, 320u, 445u, 455u, 550u}) {
            const auto tag = std::to_string(level);
            metal.roughness = level * .001f;
            auto& row = report["roughness"][tag];
            row["value"] = metal.roughness;
            const auto record = [&](const std::string& label, const Pixels& image) -> Json& {
                savePixels(output / (label + "-" + tag + ".bmp"), image, width, height);
                auto& m = row[label];
                m = metrics(image);
                if (previous.count(label)) m["adjacentMae"] = meanError(image, previous[label], all);
                previous[label] = image;
                return m;
            };
            Pixels reference;
            if (testHardware) {
                gi.method = Method::PathTracing;
                gi.mode = GlobalIlluminationMode::Progressive;
                settings.hardwareRayTracing = true;
                settings.hardwareRayTracingReflections = false;
                settings.debugView = 0;
                renderer.resetGlobalIllumination();
                for (unsigned i = 1; i < samples / gi.samplesPerFrame; ++i) frame();
                reference = frame(true);
                require(renderer.globalIlluminationStatus().accumulatedSamples == samples, "Incomplete path reference.");
                record("progressive", reference)["samples"] = samples;
            }
            for (bool hardware : {false, true}) {
                if (hardware && !testHardware) continue;
                gi.method = Method::ScreenSpace;
                settings.hardwareRayTracing = settings.hardwareRayTracingReflections = hardware;
                settings.debugView = 11;
                const std::string label = hardware ? "dxr" : "software";
                const auto image = frame(true);
                auto& m = record(label, image);
                require(frame(true) == image, "Stationary metal reflection changed between frames.");
                // Compare the transition region, position and recovered light
                // together. Darkening the mirror alone must not pass the test.
                const auto edge = m["penumbra"].get<unsigned>();
                const auto x = m["centerX"].get<double>();
                if (level == 45)
                    require(m["bright"].get<unsigned>() > 1150 && edge < 100, "Polished silhouette lost detail.");
                if (level == 165 || level == 255 || level == 455)
                    require(std::abs(x - center.at(label)) < 1.75 && m["adjacentMae"].get<double>() < .006,
                        "Reflection jumped across a roughness boundary.");
                center[label] = x;
                if (level == 165 || level == 320 || level == 550)
                    require(edge > (level == 165 ? 1000u : level == 320 ? 6000u : 12000u),
                        "The reflection did not spread with roughness.");
                if (testHardware) {
                    const auto& path = row["progressive"];
                    const double ratio = m["radiance"].get<double>() / path["radiance"].get<double>();
                    const double mae = meanError(image, reference, all);
                    m["radianceRatio"] = ratio;
                    m["referenceMae"] = mae;
                    require(ratio > .82 && ratio < 1.18 && mae < .015 &&
                        std::abs(x - path["centerX"].get<double>()) < 3.0 &&
                        std::abs(m["centerY"].get<double>() - path["centerY"].get<double>()) < 3.0,
                        "Metal reflection drifted from the path reference at " + label + "-" + tag);
                }
                if (level == 45 || level == 165 || level == 320 || level == 550) time(m, hardware);
                if (level == 320) {
                    std::swap(card.baseColor[0], card.baseColor[2]);
                    const auto blue = frame(true);
                    const auto mean = meanColour(blue, all);
                    require(mean[2] > 2 * mean[0] && meanColour(image, all)[0] > 2 * mean[0],
                        "Changing the off-camera card did not recolour the metal.");
                    m["recolouredPixels"] = changedPixels(image, blue);
                    std::swap(card.baseColor[0], card.baseColor[2]);
                    require(frame(true) == image, "Card colour edit left stale reflections.");
                }
            }
            publish();
        }
        metal.roughness = .32f;
        ++settings.viewportWidth;
        ++settings.viewportHeight;
        require(renderer.ensureSceneTargetSize(width + 37, height + 29, error), error);
        for (bool hardware : {false, true}) {
            if (hardware && !testHardware) continue;
            settings.hardwareRayTracing = settings.hardwareRayTracingReflections = hardware;
            settings.viewportX = settings.viewportY = 0;
            const auto origin = frame(true);
            settings.viewportX = 17;
            settings.viewportY = 11;
            const auto offset = frame(true);
            const auto changed = changedPixels(origin, offset, 0);
            report["oddViewportChanges"][hardware ? "dxr" : "software"] = changed;
            require(visiblePixels(origin) > 1000 && changed == 0, "Moving the odd-sized viewport changed the reflection.");
        }
        report["dispatches"] = renderer.hardwareRayTracingDispatchCount() - initialDispatches;
        report["validationErrors"] = renderer.validationErrorCount();
        require(renderer.validationErrorCount() == 0, "Metal reflection graphics validation failed.");
        report["passed"] = true;
        publish();
    } catch (const std::exception& failure) {
        report["failure"] = failure.what();
        report["validationErrors"] = renderer.validationErrorCount();
        publish();
        throw;
    }
}
