# Local build acceleration. MSBuild needs /MP to parallelize files inside a
# project; Ninja/Make already schedule individual compiler invocations.
# PCH and unity remain opt-in because they change translation-unit boundaries.

option(RA_MP "Enable MSVC multi-processor compilation for Visual Studio generators" ON)
option(RA_PCH "Use a precompiled header with STL + Win32/D3D public headers (experimental)" OFF)
option(RA_UNITY_BUILD "Merge engine TUs into unity/jumbo batches; vendor TUs stay separate (experimental)" OFF)

if(RA_MP AND MSVC AND CMAKE_GENERATOR MATCHES "^Visual Studio")
    add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/MP>")
endif()

# Applies the selected acceleration settings to one target. Call after the
# target exists and after its sources are attached.
function(ra_apply_build_acceleration target)
    if(RA_PCH)
        # Only public/standard headers, never engine-private headers: the PCH is
        # force-included (/FI) before every TU, so engine headers could change
        # include ordering for TUs that intentionally include them late.
        target_precompile_headers(${target} PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ra_pch.h")
    endif()

    if(RA_UNITY_BUILD)
        set_target_properties(${target} PROPERTIES
            UNITY_BUILD ON
            UNITY_BUILD_MODE BATCH
            UNITY_BUILD_BATCH_SIZE 8)
    endif()
endfunction()
