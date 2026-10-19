add_executable(vjlink-core-regressions
    core_regressions.c
    ../src/state/state_recovery.c
    ../src/audio/manual_bpm_mailbox.c
    ../src/audio/band_edges.c
    ../src/controls/pending_param_queue.c
    ../src/rendering/effect_load_guard.c
    ../src/rendering/strobe_limiter.c
    ../src/rendering/audio_routing.c
    ../src/presets/cjson/cJSON.c
)

target_include_directories(vjlink-core-regressions PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
)

if(WIN32)
    target_compile_definitions(vjlink-core-regressions PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
    )
endif()

add_test(NAME vjlink-core-regressions COMMAND vjlink-core-regressions)

find_program(NODE_EXECUTABLE node)
if(NODE_EXECUTABLE)
    add_test(
        NAME vjlink-web-ui-regressions
        COMMAND "${NODE_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/web_ui_regressions.test.js"
    )
else()
    message(STATUS "Node.js not found: skipping Web UI regression test")
endif()

find_program(PYTHON_EXECUTABLE NAMES python3 python)
if(PYTHON_EXECUTABLE)
    add_test(
        NAME vjlink-effect-system-audit
        COMMAND "${PYTHON_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/effect_audit.py"
    )
    add_test(
        NAME vjlink-effect-reactions-current
        COMMAND "${PYTHON_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/effect_reactions.py" --check
    )
    add_test(
        NAME vjlink-embedded-effect-meta-current
        COMMAND "${PYTHON_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/gen_ui_effect_meta.py" --check
    )
else()
    message(STATUS "Python not found: skipping effect metadata checks")
endif()

if(WIN32)
    set(POWERSHELL_EXECUTABLE "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe")
    if(NOT EXISTS "${POWERSHELL_EXECUTABLE}")
        find_program(POWERSHELL_EXECUTABLE NAMES powershell pwsh REQUIRED)
    endif()
    add_test(
        NAME vjlink-hex-shader-compile
        COMMAND "${POWERSHELL_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
            -File "${CMAKE_CURRENT_SOURCE_DIR}/hex_shader_compile.test.ps1"
    )
    add_test(
        NAME vjlink-screen-ring-shader-compile
        COMMAND "${POWERSHELL_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
            -File "${CMAKE_CURRENT_SOURCE_DIR}/screen_ring_shader_compile.test.ps1"
    )
    add_test(
        NAME vjlink-laser-fan-shader-compile
        COMMAND "${POWERSHELL_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
            -File "${CMAKE_CURRENT_SOURCE_DIR}/laser_fan_shader_compile.test.ps1"
    )
    add_test(
        NAME vjlink-laser-fan-visibility
        COMMAND "${POWERSHELL_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
            -File "${CMAKE_CURRENT_SOURCE_DIR}/laser_fan_visibility.test.ps1"
    )
    add_test(
        NAME vjlink-crt-scanlines-shader-compile
        COMMAND "${POWERSHELL_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
            -File "${CMAKE_CURRENT_SOURCE_DIR}/effect_shader_compile.test.ps1"
            -Effect "retro/crt_scanlines.effect"
    )
    add_test(
        NAME vjlink-liquid-sim-shader-compile
        COMMAND "${POWERSHELL_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
            -File "${CMAKE_CURRENT_SOURCE_DIR}/effect_shader_compile.test.ps1"
            -Effect "plasma/liquid_sim.effect"
    )
    add_test(
        NAME vjlink-effect-standard-param-contract
        COMMAND "${POWERSHELL_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
            -File "${CMAKE_CURRENT_SOURCE_DIR}/effect_standard_param_contract.test.ps1"
    )
    add_test(
        NAME vjlink-effect-library-shader-compile
        COMMAND "${POWERSHELL_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
            -File "${CMAKE_CURRENT_SOURCE_DIR}/effect_library_shader_compile.test.ps1"
    )
endif()
