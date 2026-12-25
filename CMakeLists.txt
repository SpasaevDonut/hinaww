cmake_minimum_required(VERSION 3.20)
project(hinaww VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(HINAWW_BUILD_GUI "Build GTK4 GUI into the hinaww launcher" ON)
option(HINAWW_BUILD_TESTS "Build unit and integration tests" ON)

find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)
find_package(PkgConfig QUIET)

# ---------------------------------------------------------------------------
# libhinaww.so — Minimalist LD_PRELOAD hook for native Linux CS2
# Links ONLY against libraries guaranteed to be host-overridden inside
# SteamLinuxRuntime_sniper (libc, libm, libdl, libpthread, libstdc++, libz).
# ---------------------------------------------------------------------------
add_library(hinaww_hook SHARED
    src/common/string_tools.cpp
    src/hook/linux_hooks.cpp
    src/hook/addresses.cpp
    src/hook/console.cpp
    src/hook/mirv_time.cpp
    src/hook/math_campath.cpp
    src/hook/mirv_campath.cpp
    src/hook/mirv_camio.cpp
    src/hook/mirv_input.cpp
    src/hook/mirv_cmd.cpp
    src/hook/mirv_skip.cpp
    src/hook/output_path.cpp
    src/hook/image_output.cpp
    src/hook/ffmpeg_stream.cpp
    src/hook/rec_settings.cpp
    src/hook/scene_filter.cpp
    src/hook/render_service.cpp
    src/hook/campath_drawer.cpp
    src/hook/vulkan_streams.cpp
    src/hook/wav_redirect.cpp
    src/hook/mirv_commands.cpp
    src/hook/main.cpp
)

set_target_properties(hinaww_hook PROPERTIES
    OUTPUT_NAME "hinaww"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

target_include_directories(hinaww_hook PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_options(hinaww_hook PRIVATE
    -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
    -fno-omit-frame-pointer
)

target_link_libraries(hinaww_hook PRIVATE
    Threads::Threads
    ZLIB::ZLIB
    ${CMAKE_DL_LIBS}
)

target_link_options(hinaww_hook PRIVATE
    -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/hook/hinaww.version
    -Wl,--exclude-libs,ALL
)

# ---------------------------------------------------------------------------
# hinaww — Minimalist tasteful launcher (GTK4 GUI + CLI)
# ---------------------------------------------------------------------------
add_executable(hinaww
    src/common/string_tools.cpp
    src/launcher/launcher_core.cpp
    src/launcher/main.cpp
)

target_include_directories(hinaww PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_options(hinaww PRIVATE
    -Wall -Wextra -Wno-unused-parameter
)

target_link_libraries(hinaww PRIVATE
    Threads::Threads
)

if(HINAWW_BUILD_GUI AND PkgConfig_FOUND)
    pkg_check_modules(GTK4 IMPORTED_TARGET gtk4)
    if(GTK4_FOUND)
        target_compile_definitions(hinaww PRIVATE HINAWW_HAS_GTK4=1)
        target_link_libraries(hinaww PRIVATE PkgConfig::GTK4)
    else()
        message(STATUS "GTK4 not found — building hinaww launcher in CLI-only mode")
    endif()
endif()

# ---------------------------------------------------------------------------
# Tests (unit + integration against CS2 Linux binaries)
# ---------------------------------------------------------------------------
if(HINAWW_BUILD_TESTS)
    enable_testing()

    add_executable(test_campath
        tests/test_campath.cpp
        src/common/string_tools.cpp
        src/hook/math_campath.cpp
        src/hook/mirv_campath.cpp
        src/hook/mirv_camio.cpp
        src/hook/mirv_time.cpp
        src/hook/campath_drawer.cpp
        src/hook/console.cpp
    )
    target_include_directories(test_campath PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(test_campath PRIVATE HINAWW_UNIT_TEST=1)
    target_link_libraries(test_campath PRIVATE Threads::Threads)
    add_test(NAME campath COMMAND test_campath)

    add_executable(test_streams
        tests/test_streams.cpp
        src/common/string_tools.cpp
        src/hook/linux_hooks.cpp
        src/hook/addresses.cpp
        src/hook/console.cpp
        src/hook/mirv_time.cpp
        src/hook/math_campath.cpp
        src/hook/mirv_campath.cpp
        src/hook/mirv_camio.cpp
        src/hook/output_path.cpp
        src/hook/image_output.cpp
        src/hook/ffmpeg_stream.cpp
        src/hook/rec_settings.cpp
        src/hook/scene_filter.cpp
        src/hook/render_service.cpp
        src/hook/campath_drawer.cpp
        src/hook/vulkan_streams.cpp
        src/hook/wav_redirect.cpp
    )
    target_include_directories(test_streams PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(test_streams PRIVATE HINAWW_UNIT_TEST=1)
    target_link_libraries(test_streams PRIVATE Threads::Threads ZLIB::ZLIB ${CMAKE_DL_LIBS})
    add_test(NAME streams COMMAND test_streams)

    add_executable(test_elf_resolver
        tests/test_elf_resolver.cpp
        src/common/string_tools.cpp
        src/hook/linux_hooks.cpp
        src/hook/addresses.cpp
    )
    target_include_directories(test_elf_resolver PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(test_elf_resolver PRIVATE HINAWW_UNIT_TEST=1)
    target_link_libraries(test_elf_resolver PRIVATE ${CMAKE_DL_LIBS})
    add_test(NAME elf_resolver COMMAND test_elf_resolver)
endif()

install(TARGETS hinaww hinaww_hook
    RUNTIME DESTINATION bin
    LIBRARY DESTINATION lib/hinaww
)
