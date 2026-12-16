// Experimental precompiled header (RA_PCH): STL + Win32/D3D public headers only.
//
// Do not add engine-private headers here: this file is force-included (/FI)
// before every engine TU, which would change include ordering for TUs that
// deliberately include engine headers after their own declarations.
//
// Engine targets already define NOMINMAX per-TU with #ifndef guards; defining it
// here keeps <windows.h> from injecting min/max macros into the STL headers.
#ifndef RA_PCH_H
#define RA_PCH_H

#ifndef NOMINMAX
#define NOMINMAX
#endif

// STL containers/utilities shared by most engine TUs.
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

// Win32 + D3D11/D3D12 public headers used by the renderer and Windows layer.
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <wincodec.h>

#endif // RA_PCH_H
