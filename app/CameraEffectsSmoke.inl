// GPU evidence for the camera effects, kept separate from the projection cases.
namespace {
void runCameraEffectsSmoke(rae::renderer::SceneRenderer& renderer,
    const std::filesystem::path& directory, nlohmann::json& report) {
    using namespace rae;
    std::string error;
    assets::AssetLibrary assets; assets.createDefaults();
    for (unsigned i=0; i<2; ++i) {
        assets::MaterialAsset m; m.id=2001+i; m.name=i?"White bars":"Dark bars";
        m.grid=false; m.metallic=0; m.roughness=1;
        for (float& c:m.baseColor) c=i?.9f:.006f;
        assets.materials.push_back(m);
    }
    scene::World world; world.blackBackground=true;
    constexpr float tangent=.2679491924f; // tan(30 degree vertical FOV / 2).
    // Three equally sized projected stripe targets at 2, 5 and 9 metres.
    // Each has a known planar front face, so focus/blur can be tested by pixels.
    for (unsigned panel=0; panel<3; ++panel) {
        const float depth=panel==0?2.f:panel==1?5.f:9.f;
        const float unitsPerPixel=2*depth*tangent/height;
        for (unsigned stripe=0; stripe<12; ++stripe) {
            const float pixelX=25.f+panel*100.f+stripe*6.f+3.f;
            auto id=world.createActor("DOF stripe",3,2001+(stripe%2));
            auto& tr=world.findActor(id)->transform;
            tr.position[0]=(pixelX-width*.5f)*unitsPerPixel;
            tr.position[2]=-depth-.005f;
            tr.scale[0]=3*unitsPerPixel; tr.scale[1]=50*unitsPerPixel; tr.scale[2]=.005f;
        }
    }
    renderer::SceneSettings settings;
    settings.offscreenTarget=true; settings.viewportWidth=width; settings.viewportHeight=height;
    settings.cameraPose.emplace(); settings.cameraLens.verticalFovDegrees=30;
    settings.shadowMethod=renderer::ShadowMethod::Disabled;
    auto& dof=settings.cameraLens.depthOfField;
    dof.focusDistance=5; dof.fStop=.7f; dof.sensorHeightMm=36;
    const auto render=[&](const char* name) {
        diagnostics::beginFrame(); const bool ok=renderer.render(settings,world,assets,error); diagnostics::endFrame();
        require(ok,error); auto pixels=read(renderer);
        if(name) save(directory/(std::string(name)+".bmp"),pixels);
        return pixels;
    };
    const auto delta=[](const Pixels& a,const Pixels& b,int panel) {
        double total=0; unsigned n=0;
        for(unsigned y=100;y<140;++y) for(unsigned x=35u+unsigned(panel)*100u;x<87u+unsigned(panel)*100u;++x)
            for(unsigned c=0;c<3;++c) { total+=std::abs(int(a[(y*width+x)*4+c])-int(b[(y*width+x)*4+c])); ++n; }
        return total/n;
    };
    const auto contrast=[](const Pixels& pixels,int panel) {
        double total=0; unsigned n=0;
        for(unsigned y=100;y<140;++y) for(unsigned x=35u+unsigned(panel)*100u;x<81u+unsigned(panel)*100u;++x) {
            const double gradient=int(pixels[(y*width+x)*4])-int(pixels[(y*width+x+1)*4]);
            total+=gradient*gradient; ++n;
        }
        return std::sqrt(total/n);
    };
    require(renderer.ensureSceneTargetSize(width,height,error),error);
    const auto sharp=render("dof-disabled");
    dof.enabled=true;
    const auto blurred=render("dof-focus-middle");
    for(int panel=0;panel<3;++panel) {
        report["dofRaster"][std::to_string(panel)]={{"meanChange",delta(sharp,blurred,panel)},
            {"sharpContrast",contrast(sharp,panel)},{"blurredContrast",contrast(blurred,panel)}};
    }
    require(delta(sharp,blurred,1)<1.0,"DOF blurs the in-focus plane.");
    require(delta(sharp,blurred,0)>5 && delta(sharp,blurred,2)>5,"DOF does not blur both near and far targets.");
    require(contrast(blurred,0)<contrast(sharp,0)*.8 && contrast(blurred,2)<contrast(sharp,2)*.8,
        "DOF did not reduce out-of-focus high-frequency contrast.");
    dof.focusDistance=2;
    const auto focusNear=render("dof-focus-near");
    require(delta(sharp,focusNear,0)<1 && delta(sharp,focusNear,1)>5,"Focus distance does not move the sharp plane.");
    dof.focusDistance=5; dof.fStop=32;
    const auto closed=render("dof-closed-aperture");
    require(delta(sharp,closed,0)<delta(sharp,blurred,0)*.5,"Closing the aperture does not reduce blur.");
    dof.fStop=.7f; settings.path=renderer::RenderPath::Forward;
    const auto forward=render("dof-forward");
    require(delta(blurred,forward,0)<1 && delta(blurred,forward,2)<1,"Forward/Deferred DOF mismatch.");
    settings.path=renderer::RenderPath::Deferred;
    settings.debugView=2;
    const auto debugDof=render(nullptr); dof.enabled=false;
    require(debugDof==render(nullptr),"DOF modifies diagnostic data views.");
    settings.debugView=0; settings.cameraLens.projection=camera::Projection::Orthographic;
    const auto ortho=render(nullptr); dof.enabled=true;
    require(ortho==render(nullptr),"DOF must be inactive for orthographic projection.");
    settings.cameraLens.projection=camera::Projection::Perspective;
    dof.focusDistance=.01f;
    require(render(nullptr)==sharp,"Invalid focus plane must preserve pinhole rendering.");
    dof.focusDistance=5;
    // Candidate shader failures must preserve the active DOF pipeline too.
    require(!renderer.applyShaderSource("this is deliberately not HLSL",error),"Invalid shader unexpectedly compiled.");
    require(render(nullptr)==blurred,"Failed shader candidate destroyed the active DOF pipeline.");
    require(renderer.applyShaderSource("Surface EvaluateMaterial(float3 p,float3 n,Surface m) { return m; }",error),error);
    require(render(nullptr)==blurred,"Successful shader publication changed the DOF result unexpectedly.");
    std::cout<<"PASS: camera: DOF near/far blur, focus plane, aperture, Forward/Deferred, debug/ortho fallback and shader rollback.\n";
    report["checks"].push_back("DOF GPU focus, aperture, projection/debug fallbacks and candidate shader publication.");
    // All four independent outputs coexist; refreshing one cannot overwrite another.
    const renderer::PreviewSlot slots[]={renderer::PreviewSlot::Viewport0,renderer::PreviewSlot::Viewport1,
        renderer::PreviewSlot::Viewport2,renderer::PreviewSlot::Viewport3};
    Pixels views[4];
    for(unsigned i=0;i<4;++i) {
        auto view=settings; view.cameraPose->position[0]=float(i)*.3f;
        require(renderer.renderViewportPreview(view,world,assets,nullptr,200,150,error,slots[i]),error);
        unsigned w=0,h=0;
        require(renderer.readPreviewPixels(slots[i],views[i],w,h,error)&&w==200&&h==150,error);
        require(covered(views[i])>200,"Quad output is blank.");
    }
    for(unsigned i=0;i<4;++i) {
        Pixels now; unsigned w=0,h=0;
        require(renderer.readPreviewPixels(slots[i],now,w,h,error)&&now==views[i],"Another viewport overwrote a retained image.");
        if(i) require(views[i]!=views[0],"Independent viewport cameras produced an identical image.");
    }
    require(renderer.ensureSceneTargetSize(width,height,error),error);
    require(render(nullptr)==blurred,"Quad previews polluted main scene output.");
    std::cout<<"PASS: camera: Four independent viewport output textures and main image isolation.\n";
    report["checks"].push_back("Four independent viewport outputs preserve their own camera images.");
    if(renderer.hardwareRayTracingSupported()) {
        const auto start=renderer.hardwareRayTracingDispatchCount();
        settings.offscreenTarget=false; settings.editorViewport=true; settings.hardwareRayTracing=true;
        settings.globalIllumination.method=renderer::GlobalIlluminationMethod::PathTracing;
        settings.globalIllumination.mode=renderer::GlobalIlluminationMode::Progressive;
        settings.globalIllumination.samplesPerFrame=16; settings.globalIllumination.targetSamples=128;
        settings.globalIllumination.maxBounces=1;
        dof.enabled=false;
        for(unsigned i=0;i<8;++i) render(nullptr);
        const auto pinhole=render("dof-pt-pinhole");
        dof.enabled=true;
        render(nullptr);
        require(renderer.globalIlluminationStatus().accumulatedSamples==16,"Thin-lens enable did not reset progressive history.");
        for(unsigned i=1;i<8;++i) render(nullptr);
        const auto lens=render("dof-pt-thin-lens");
        const auto hasLensPasses = [&](bool expected) {
            const auto& passes = renderer.diagnosticsFrame().passes;
            for (const auto* name : {"Depth of field source copy", "Screen-space depth of field"})
                if (std::any_of(passes.begin(), passes.end(), [name](const auto& pass) {
                    return pass.name == name;
                }) != expected) return false;
            return true;
        };
        require(renderer.renderFeatures().at(renderer::RenderFeature::DepthOfField).state ==
            renderer::FeatureState::Degraded && hasLensPasses(false),
            "Progressive thin-lens rays must bypass both raster DOF stages.");
        report["dofPathTracing"]={{"nearChange",delta(pinhole,lens,0)}, {"focusChange",delta(pinhole,lens,1)},
            {"farChange",delta(pinhole,lens,2)}};
        require(delta(pinhole,lens,0)>5 && delta(pinhole,lens,2)>5,"Thin-lens rays do not blur near/far targets.");
        require(delta(pinhole,lens,1)<delta(pinhole,lens,0)*.5,"Thin-lens focal plane is not sharp.");
        dof.focusDistance=2; render(nullptr);
        require(renderer.globalIlluminationStatus().accumulatedSamples==16,"Thin-lens focus did not reset progressive history.");
        dof.fStop=4; render(nullptr);
        require(renderer.globalIlluminationStatus().accumulatedSamples==16,"Thin-lens aperture did not reset progressive history.");
        settings.viewId=27; render(nullptr);
        require(renderer.globalIlluminationStatus().accumulatedSamples==16,"Active viewport identity reused another view's history.");
        settings.globalIllumination.mode=renderer::GlobalIlluminationMode::Realtime;
        settings.globalIllumination.samplesPerFrame=1; dof.focusDistance=5; dof.fStop=.7f;
        render(nullptr); render(nullptr);
        const auto realtimeHistory=renderer.globalIlluminationStatus().historyRevision;
        dof.focusDistance=2; const auto realtimeLens = render("dof-realtime");
        const double transportDelta = delta(realtimeLens, focusNear, 0);
        report["dofRealtimeIndirectChange"] = transportDelta;
        require(transportDelta > 1, "Realtime DOF reused a raster image without indirect lighting.");
        require(renderer.renderFeatures().isActive(renderer::RenderFeature::DepthOfField) && hasLensPasses(true),
            "Realtime path tracing must use raster depth of field.");
        require(renderer.globalIlluminationStatus().historyRevision==realtimeHistory,"Realtime postprocess DOF reset GI history.");
        const auto currentSamples=renderer.globalIlluminationStatus().accumulatedSamples;
        require(renderer.renderViewportPreview(settings,world,assets,nullptr,200,150,error,slots[2]),error);
        require(renderer.ensureSceneTargetSize(width,height,error),error); render(nullptr);
        require(renderer.globalIlluminationStatus().historyRevision==realtimeHistory &&
            renderer.globalIlluminationStatus().accumulatedSamples>=currentSamples,"Passive quad view invalidated active GI.");
        report["dofHardwareDispatches"]=renderer.hardwareRayTracingDispatchCount()-start;
        report["checks"].push_back("Real DXR thin-lens focus and progressive/realtime history semantics, quad isolation.");
        std::cout<<"PASS: camera: DXR thin-lens blur/focal plane, progressive lens and ViewId resets, realtime postprocess and quad history isolation.\n";
    }
}
}

// Both backends render the same pixel-aligned rectangles. The foreground covers
// the selected rectangle's right half, but extends beyond its right boundary.
void runSelectionEffectsSmoke(rae::renderer::SceneRenderer& renderer,
    const std::filesystem::path& directory, nlohmann::json& report) {
    using namespace rae;
    using AA = renderer::AntiAliasingMethod;
    std::string error;
    const auto oldWidth = renderer.sceneTextureWidth(), oldHeight = renderer.sceneTextureHeight();
    require(renderer.ensureSceneTargetSize(width, height, error), error);
    assets::AssetLibrary assets;
    assets.createDefaults();
    scene::World world;
    world.blackBackground = true;
    const auto panel = [&](int left, int right, int halfHeight, float depth, float gray) {
        assets::MaterialAsset material;
        material.id = 3001 + world.actors.size();
        material.name = "Outline panel";
        material.grid = false;
        for (auto& component : material.baseColor) component = gray;
        assets.materials.push_back(material);
        const auto actor = world.createActor("Outline panel", 3, material.id);
        auto& tr = world.findActor(actor)->transform;
        const float unit = 2 * depth * .2679491924f / height;
        tr.position[0] = ((left + right) * .5f - width * .5f) * unit;
        tr.position[2] = -depth - .005f;
        tr.scale[0] = (right - left) * .5f * unit;
        tr.scale[1] = halfHeight * unit;
        tr.scale[2] = .005f;
        return actor;
    };
    const std::uint64_t ids[] = {panel(60, 220, 50, 5, .6f), panel(165, 275, 65, 2, .09f)};
    renderer::SceneSettings settings;
    settings.editorViewport = true;
    settings.viewportWidth = width;
    settings.viewportHeight = height;
    settings.cameraPose.emplace();
    settings.cameraLens.verticalFovDegrees = 30;
    settings.shadowMethod = renderer::ShadowMethod::Disabled;
    settings.debugView = 1;
    settings.outlineColor[0] = settings.outlineColor[2] = 0;
    settings.outlineColor[1] = 1;
    settings.outlineActors = ids;
    const auto render = [&](const char* name = nullptr) {
        diagnostics::beginFrame();
        const bool ok = renderer.render(settings, world, assets, error);
        diagnostics::endFrame();
        require(ok, error);
        std::uint32_t w = 0, h = 0;
        Pixels target, pixels(width * height * 4);
        require(renderer.readScenePixels(target, w, h, error), error);
        require(w >= settings.viewportX + width && h >= settings.viewportY + height, "Outline viewport exceeds target.");
        for (unsigned y = 0; y < height; ++y)
            std::memcpy(&pixels[y * width * 4], &target[((y + settings.viewportY) * w + settings.viewportX) * 4], width * 4);
        if (name) save(directory / (std::string(name) + ".bmp"), pixels);
        return pixels;
    };
    // A grayscale fixture also catches residual selection color in AA history.
    const auto green = [](const Pixels& image, unsigned x, unsigned y) {
        const auto p = (y * width + x) * 4;
        return int(image[p + 1]) - std::max(image[p], image[p + 2]);
    };
    const auto base = render("selection-off");
    require(!renderer.renderFeatures().isActive(renderer::RenderFeature::SelectionOutline),
        "Empty selection ran the outline pipeline.");
    settings.outlineActorCount = 1;
    const auto selected = render("selection-occluded");
    require(renderer.renderFeatures().isActive(renderer::RenderFeature::SelectionOutline),
        "Selection outline was not active.");
    unsigned dashes = 0;
    for (unsigned y = 80; y < 160; ++y) {
        require(green(selected, 58, y) == 255 && green(selected, 59, y) == 255 &&
            green(selected, 57, y) == 0, "Visible ring is not two solid pixels wide.");
        require(green(selected, 165, y) == 0 && green(selected, 190, y) == 0 &&
            green(selected, 100, y) == 0, "Selection filled an interior or painted over a nearer object.");
        const bool lit = green(selected, 220, y) > 200;
        require(lit == (((220 + y) & 7) < 4), "Occluded edge did not follow the four-on, four-off dash pattern.");
        dashes += lit;
    }
    settings.outlineFrontObjects = true;
    require(green(render(), 165, 110) == 255, "Front-object outline setting had no effect.");
    settings.outlineFrontObjects = false;
    settings.outlineThickness = 4;
    settings.outlineColor[3] = .5f;
    const auto wide = render();
    require(std::abs(green(wide, 56, 110) - 128) <= 1 && green(wide, 55, 110) == 0,
        "Ring width or source-alpha blending is incorrect.");
    settings.outlineColor[3] = 1;
    settings.outlineThickness = 2;
    settings.outlineActors = ids + 1;
    const auto hovered = render();
    require(green(hovered, 59, 110) == 0 && green(hovered, 275, 110) == 255,
        "Switching outline target retained the previous actor.");
    settings.outlineActors = ids;
    settings.outlineActorCount = 2;
    const auto combined = render("selection-multiple");
    require(green(combined, 59, 110) == 255 && green(combined, 275, 110) == 255,
        "Multi-selection omitted a visible edge.");
    settings.outlineActorCount = 0;
    require(render() == base, "Clearing the selection did not restore the original image.");
    auto& lens = settings.cameraLens.depthOfField;
    lens.enabled = true;
    lens.focusDistance = 2;
    lens.fStop = .7f;
    lens.sensorHeightMm = 36;
    const auto blurred = render();
    std::size_t blurredPixels = 0;
    for (std::size_t p = 0; p < base.size(); p += 4)
        blurredPixels += std::abs(int(base[p]) - int(blurred[p])) > 3;
    require(blurredPixels > 100, "Screen-space lens did not affect the out-of-focus panel.");
    settings.outlineActorCount = 1;
    const auto focused = render("selection-dof");
    require(renderer.ensureSceneTargetSize(width + 65, height + 51, error), error);
    settings.viewportX = 37;
    settings.viewportY = 18;
    require(render("selection-dof-inset") == focused, "Moving the viewport shifted the lens or dashed outline.");
    settings.viewportX = settings.viewportY = 0;
    require(renderer.ensureSceneTargetSize(width, height, error), error);
    settings.path = renderer::RenderPath::Forward;
    settings.antiAliasing.method = AA::FXAA;
    const auto fxaa = render("selection-dof-fxaa");
    require(renderer.antiAliasingStatus().effective == AA::FXAA && green(fxaa, 58, 110) == 255,
        "Forward FXAA or DOF blurred the outline.");
    constexpr auto slot = renderer::PreviewSlot::Viewport3;
    require(renderer.renderViewportPreview(settings, world, assets, nullptr, width, height, error, slot), error);
    Pixels preview;
    std::uint32_t pw = 0, ph = 0;
    require(renderer.readPreviewPixels(slot, preview, pw, ph, error), error);
    require(pw == width && ph == height && preview == fxaa, "Viewport preview changed the effect chain.");
    settings.path = renderer::RenderPath::Deferred;
    settings.antiAliasing.method = AA::TAA;
    const auto taa = render("selection-dof-taa");
    const auto history = renderer.antiAliasingStatus();
    require(history.effective == AA::TAA && green(taa, 58, 110) == 255, "TAA or DOF blurred the outline.");
    settings.outlineActorCount = 0;
    const auto cleared = render();
    require(renderer.antiAliasingStatus().historyRevision == history.historyRevision &&
        renderer.antiAliasingStatus().accumulatedFrames == history.accumulatedFrames + 1,
        "Changing selection reset the TAA history.");
    int greenResidue = 0;
    for (std::size_t p = 0; p < cleared.size(); p += 4)
        greenResidue = std::max(greenResidue, int(cleared[p + 1]) - int(cleared[p]));
    require(greenResidue <= 1, "Selection color leaked into TAA history.");
    report["selection"] = {{"hiddenEdgeLitPixels", dashes}, {"hiddenEdgeSamples", 80}, {"dofChangedPixels", blurredPixels},
        {"insetPixelsIdentical", true}, {"taaHistoryPreserved", true}, {"previewPixelsIdentical", true}};
    require(renderer.ensureSceneTargetSize(oldWidth, oldHeight, error), error);
}
