#pragma once

#include <RestArtEngine/Renderer/RenderDiagnostics.h>

#include <string>
#include <string_view>

namespace rae::renderer {

// Version 3 includes the compiled resource graph. Legacy version 2 bundles
// remain readable and retain v2 when saved without graph data. Image bytes
// belong to the container. Throws on invalid or oversized input.
[[nodiscard]] std::string encodeCaptureMetadata(const RenderFrameCapture& capture);

// Validates the complete schema, sizes and values before replacing capture.
// Failure returns an explanation and leaves the previous capture untouched.
bool decodeCaptureMetadata(std::string_view json, RenderFrameCapture& capture, std::string& error);

} // namespace rae::renderer
