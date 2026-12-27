cmake_minimum_required(VERSION 3.22)

cmake_policy(SET CMP0091 NEW)
cmake_policy(SET CMP0141 NEW)
# Release builds keep a PDB next to the exe (build directory only, never packaged) so crash offsets
# from Windows Error Reporting can be mapped to source lines.
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<$<CONFIG:Debug,RelWithDebInfo,Release>:ProgramDatabase>")
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Single source of truth for the release version. CI appends its run number as the fourth
# component through -DPELLIC_BUILD_NUMBER=<n> (FileVersion x.y.z.n); local builds use 0.
project(Pellic VERSION 1.0.10 LANGUAGES CXX RC)

set(PELLIC_BUILD_NUMBER "0" CACHE STRING "Fourth version component (CI run number)")
if(NOT PELLIC_BUILD_NUMBER MATCHES "^[0-9]+$")
    message(FATAL_ERROR "PELLIC_BUILD_NUMBER must be a non-negative integer")
endif()
set(PELLIC_FILE_VERSION "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH}.${PELLIC_BUILD_NUMBER}")
set(PELLIC_VERSION_RC "${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},${PELLIC_BUILD_NUMBER}")
set(PELLIC_RESOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/resources")
configure_file(resources/app.rc.in ${CMAKE_CURRENT_BINARY_DIR}/app.rc @ONLY)
message(STATUS "Pellic version ${PELLIC_FILE_VERSION}")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(pellic_core STATIC
    src/core/bar_placement.cpp
    src/core/element_probe.cpp
    src/core/element_snap.cpp
    src/core/file_drop.cpp
    src/core/gdiplus_scope.cpp
    src/core/guide_color.cpp
    src/core/hotkeys.cpp
    src/core/memory_trim.cpp
    src/core/migration.cpp
    src/core/monitor_select.cpp
    src/core/package_identity.cpp
    src/core/portable.cpp
    src/core/image_buffer.cpp
    src/core/image_format.cpp
    src/core/log.cpp
    src/core/record_args.cpp
    src/core/record_options.cpp
    src/core/settings.cpp
    src/core/startup_task.cpp
    src/core/storage.cpp
    src/core/thumbnail_cache.cpp
    src/core/ui_text.cpp
    src/core/window_snap.cpp
    src/ui/capture_overlay.cpp
    src/ui/editor_window.cpp
    src/ui/gallery_window.cpp
    src/ui/ole_drag_drop.cpp
    src/ui/settings_window.cpp
)

target_include_directories(pellic_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(pellic_core
    PUBLIC
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        PELLIC_FILE_VERSION_STRING="${PELLIC_FILE_VERSION}"
)

if(MSVC)
    target_compile_options(pellic_core
        PUBLIC
            /W4
            /WX
            /permissive-
            /utf-8
    )
endif()

target_link_libraries(pellic_core
    PUBLIC
        gdiplus
        windowscodecs
        dwmapi
        ole32
        shell32
        shlwapi
        psapi
        uxtheme
        comctl32
        msimg32
        user32
        gdi32
        advapi32
        oleaut32
        oleacc
        delayimp
)

if(MSVC)
    # MSAA (oleacc) is used only by the short-lived --element-probe helper for its
    # z-order-independent hit test; delay-loaded so the resident tray never maps it.
    target_link_options(pellic_core
        INTERFACE
            /DELAYLOAD:oleacc.dll
    )
endif()

# Screen recorder (runs only in the short-lived `--record-session` / `--video-thumb` child
# processes). Media Foundation and Direct3D/DXGI are delay-loaded so the resident tray process
# never maps them.
add_library(pellic_recorder STATIC
    src/recorder/audio_capture.cpp
    src/recorder/desktop_capture.cpp
    src/recorder/encoder_enum.cpp
    src/recorder/gif_writer.cpp
    src/recorder/media_probe.cpp
    src/recorder/mf_writer.cpp
    src/recorder/recorder_engine.cpp
    src/recorder/session_ui.cpp
)

target_link_libraries(pellic_recorder
    PUBLIC
        pellic_core
        mfplat
        mf
        mfreadwrite
        mfuuid
        d3d11
        dxgi
        delayimp
        ksuser
)

if(MSVC)
    target_link_options(pellic_recorder
        INTERFACE
            /DELAYLOAD:mfplat.dll
            /DELAYLOAD:mf.dll
            /DELAYLOAD:mfreadwrite.dll
            /DELAYLOAD:d3d11.dll
            /DELAYLOAD:dxgi.dll
    )
endif()

add_executable(Pellic WIN32
    src/app.cpp
    src/main.cpp
    src/startup/startup_task_helper.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/app.rc
)

target_include_directories(Pellic
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/resources
)

target_link_libraries(Pellic
    PRIVATE
        pellic_core
        pellic_recorder
        windowsapp
)

if(MSVC)
    target_link_options(Pellic
        PRIVATE
            /MANIFEST:NO
            /DEBUG
            /OPT:REF
            /OPT:ICF
            # WinRT (the --startup-task helper) is delay-loaded: the tray itself never maps it.
            /DELAYLOAD:api-ms-win-core-winrt-l1-1-0.dll
            /DELAYLOAD:api-ms-win-core-winrt-error-l1-1-1.dll
    )
endif()

enable_testing()

add_executable(pellic_gallery_cache_tests tests/test_gallery_cache.cpp)
target_include_directories(pellic_gallery_cache_tests PRIVATE src)
add_test(NAME pellic_gallery_cache_tests COMMAND pellic_gallery_cache_tests)

add_executable(pellic_state_tests tests/test_state.cpp)
target_include_directories(pellic_state_tests PRIVATE src)
add_test(NAME pellic_state_tests COMMAND pellic_state_tests)

add_executable(pellic_record_deadline_tests tests/test_record_deadline.cpp)
target_include_directories(pellic_record_deadline_tests PRIVATE src)
target_compile_definitions(pellic_record_deadline_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
    target_compile_options(pellic_record_deadline_tests PRIVATE /W4 /WX /permissive- /utf-8)
endif()
add_test(NAME pellic_record_deadline_tests COMMAND pellic_record_deadline_tests)
set_tests_properties(pellic_record_deadline_tests PROPERTIES TIMEOUT 45)

# Real worker, watchdog, file publication and gallery. Only this test links the
# stand-ins for desktop capture, WASAPI and the MP4 writer instead of those devices.
add_executable(pellic_record_lifecycle_tests
    tests/test_record_lifecycle.cpp
    src/recorder/recorder_engine.cpp
    src/recorder/gif_writer.cpp
)
target_link_libraries(pellic_record_lifecycle_tests PRIVATE pellic_core mfplat)
add_test(NAME pellic_record_lifecycle_tests COMMAND pellic_record_lifecycle_tests)
set_tests_properties(pellic_record_lifecycle_tests PROPERTIES TIMEOUT 60)

add_executable(pellic_tests
    tests/test_core.cpp
)

target_link_libraries(pellic_tests
    PRIVATE
        pellic_core
)

target_compile_definitions(pellic_tests PRIVATE PELLIC_SOURCE_DIR=L"${CMAKE_CURRENT_SOURCE_DIR}")

add_test(NAME pellic_core_tests COMMAND pellic_tests)

# Test-only stand-in for `Pellic.exe --element-probe` (see tests/fake_probe_helper.cpp).
add_executable(pellic_fake_probe_helper
    tests/fake_probe_helper.cpp
)

add_executable(pellic_ui_tests
    tests/test_ui_e2e.cpp
)

target_link_libraries(pellic_ui_tests
    PRIVATE
        pellic_core
)

# The app embeds a Common-Controls v6 manifest (resources/app.manifest); without it the test process
# gets comctl32 v5, which rejects the full-size TTTOOLINFOW that the editor's tooltips use.
target_link_options(pellic_ui_tests PRIVATE
    "/MANIFESTDEPENDENCY:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'")

add_dependencies(pellic_ui_tests Pellic pellic_fake_probe_helper)

add_test(NAME pellic_ui_tests COMMAND pellic_ui_tests)

add_executable(pellic_record_tests
    tests/test_record.cpp
)

target_link_libraries(pellic_record_tests
    PRIVATE
        pellic_recorder
)

add_dependencies(pellic_record_tests Pellic)

add_test(NAME pellic_record_tests COMMAND pellic_record_tests)

if(CMAKE_GENERATOR MATCHES "Ninja")
    add_test(NAME pellic_build_deps
        COMMAND ${CMAKE_COMMAND} -DNINJA=${CMAKE_MAKE_PROGRAM} -DBUILD_DIR=${CMAKE_BINARY_DIR}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_build_deps.cmake)
endif()

# Every object depends on every header. Ninja normally learns header dependencies from cl's localized
# `/showIncludes` output, and when CMake stored a wrongly decoded prefix (configure under another
# console code page than the compiler writes) it records none: after a header changed, objects built
# earlier stay stale and disagree with their neighbours about class layouts (the overlay wrote into
# PellicApp::gallery_ and the first screenshot crashed). Explicit dependencies cost a bit of rebuild
# time and make the result independent of the console code page.
file(GLOB_RECURSE PELLIC_ALL_HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/*.h")
file(GLOB_RECURSE PELLIC_ALL_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp")
set_property(SOURCE ${PELLIC_ALL_SOURCES} APPEND PROPERTY OBJECT_DEPENDS ${PELLIC_ALL_HEADERS})
