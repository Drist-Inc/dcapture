cmake_minimum_required(VERSION 3.24)
project(dcapture VERSION 0.3.3 LANGUAGES CXX C)

include(cmake/ReproducibleBuild.cmake)
include(CheckCXXCompilerFlag)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(DCAPTURE_BUILD_TESTS "Build dcapture unit tests and Z3 verification" ON)
option(DCAPTURE_INSTALL "Generate CMake install and package config rules" ON)
option(DCAPTURE_ENABLE_RTTI "Build dcapture with C++ RTTI enabled (OFF uses -fno-rtti / /GR-)" ON)
option(DCAPTURE_ENABLE_SANITIZERS "Enable ASan + UBSan" OFF)
option(DCAPTURE_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(DCAPTURE_REQUIRE_Z3 "Fail configure if python3+z3 are unavailable for formal checks" OFF)
option(DCAPTURE_ENABLE_PLATFORM_BACKENDS "Compile native platform capture backends (Linux/Windows/macOS)" ON)
option(DCAPTURE_BUILD_VCAM_WIN "Build optional Windows DirectShow virtual camera COM filter DLL" OFF)

if(DCAPTURE_ENABLE_SANITIZERS AND DCAPTURE_ENABLE_TSAN)
    message(FATAL_ERROR "DCAPTURE_ENABLE_SANITIZERS and DCAPTURE_ENABLE_TSAN are mutually exclusive")
endif()

if(MSVC AND (DCAPTURE_ENABLE_SANITIZERS OR DCAPTURE_ENABLE_TSAN))
    message(FATAL_ERROR "DCAPTURE_ENABLE_SANITIZERS / DCAPTURE_ENABLE_TSAN are not supported on MSVC")
endif()

if(DCAPTURE_REQUIRE_Z3 AND NOT DCAPTURE_BUILD_TESTS)
    message(FATAL_ERROR "DCAPTURE_REQUIRE_Z3=ON requires DCAPTURE_BUILD_TESTS=ON")
endif()

set(DCAPTURE_SOURCES
    src/core/bgra.cpp
    src/core/log.cpp
    src/core/types.cpp
    src/core/pacing.cpp
    src/core/capture_loop.cpp
    src/virtual_camera.cpp
)

if(DCAPTURE_ENABLE_PLATFORM_BACKENDS)
    if(ANDROID)
        # Android uses core stubs only.
    elseif(WIN32)
        list(APPEND DCAPTURE_SOURCES
            src/backends/windows/lock_probe.cpp
            src/backends/windows/hybrid_gpu.cpp
            src/backends/windows/subwindow_compose.cpp
            src/backends/windows/wgc_backend.cpp
            src/backends/windows/dxgi_backend.cpp
            src/backends/windows/gdi_backend.cpp
            src/backends/windows/waiter_win.cpp
            src/backends/windows/platform_windows.cpp
        )
    elseif(APPLE)
        enable_language(OBJC OBJCXX)
        add_library(dcapture_syphon_core OBJECT
            third_party/syphon/SyphonPrivate.h
            third_party/syphon/SyphonPrivate.m
            third_party/syphon/SyphonDispatch.h
            third_party/syphon/SyphonDispatch.c
            third_party/syphon/SyphonMessageQueue.h
            third_party/syphon/SyphonMessageQueue.m
            third_party/syphon/SyphonMessageReceiver.h
            third_party/syphon/SyphonMessageReceiver.m
            third_party/syphon/SyphonMessageSender.h
            third_party/syphon/SyphonMessageSender.m
            third_party/syphon/SyphonCFMessageReceiver.h
            third_party/syphon/SyphonCFMessageReceiver.m
            third_party/syphon/SyphonCFMessageSender.h
            third_party/syphon/SyphonCFMessageSender.m
            third_party/syphon/SyphonMessaging.h
            third_party/syphon/SyphonMessaging.m
            third_party/syphon/SyphonServerConnectionManager.h
            third_party/syphon/SyphonServerConnectionManager.m
            third_party/syphon/SyphonServerBase.h
            third_party/syphon/SyphonServerBase.m
            third_party/syphon/SyphonSubclassing.h
        )
        target_include_directories(dcapture_syphon_core PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/syphon"
        )
        target_compile_options(dcapture_syphon_core PRIVATE
            -Wno-deprecated-declarations
            -Wno-unused-parameter
            -include "${CMAKE_CURRENT_SOURCE_DIR}/third_party/syphon/SyphonPrefix.h"
            $<$<COMPILE_LANGUAGE:OBJC>:-fobjc-arc>
        )
        if(DCAPTURE_ENABLE_SANITIZERS)
            target_compile_options(dcapture_syphon_core PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
        elseif(DCAPTURE_ENABLE_TSAN)
            target_compile_options(dcapture_syphon_core PRIVATE -fsanitize=thread -fno-omit-frame-pointer -g)
        endif()

        list(APPEND DCAPTURE_SOURCES
            src/backends/macos/sck_backend.mm
            src/backends/macos/sck_picker.mm
            src/backends/macos/syphon_sink.mm
            src/backends/macos/waiter_mac.mm
            src/backends/macos/platform_macos.mm
            $<TARGET_OBJECTS:dcapture_syphon_core>
        )
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        list(APPEND DCAPTURE_SOURCES
            src/backends/linux/portal_dbus.cpp
            src/backends/linux/explicit_sync.cpp
            src/backends/linux/pipewire_backend.cpp
            src/backends/linux/x11_backend.cpp
            src/backends/linux/platform_linux.cpp
        )
    else()
        message(FATAL_ERROR "dcapture: unsupported target platform '${CMAKE_SYSTEM_NAME}' (supported: Linux, Windows, macOS, Android)")
    endif()
endif()

add_library(dcapture STATIC ${DCAPTURE_SOURCES})
add_library(dcapture::dcapture ALIAS dcapture)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64|x64)$"
        AND NOT CMAKE_OSX_ARCHITECTURES MATCHES "arm64" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    target_sources(dcapture PRIVATE
        src/core/bgra_sse41.cpp
        src/core/bgra_avx2.cpp
        src/core/bgra_avx512.cpp
    )
    set_source_files_properties(src/core/bgra.cpp PROPERTIES COMPILE_DEFINITIONS DCAPTURE_HAVE_AVX2)
    if(MSVC)
        if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
            set_source_files_properties(src/core/bgra_sse41.cpp PROPERTIES COMPILE_OPTIONS "-clang:-msse4.1")
        endif()
        set_source_files_properties(src/core/bgra_avx2.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
        set_source_files_properties(src/core/bgra_avx512.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX512")
    else()
        check_cxx_compiler_flag("-malign-data=cacheline" DCAPTURE_HAS_ALIGN_DATA_CACHELINE)
        set(DCAPTURE_ALIGN_FLAG "")
        if(DCAPTURE_HAS_ALIGN_DATA_CACHELINE)
            set(DCAPTURE_ALIGN_FLAG "-malign-data=cacheline")
        endif()
        # Keep runtime detection and the fallback portable even with a native parent build.
        set_source_files_properties(src/core/bgra.cpp PROPERTIES
            COMPILE_OPTIONS "-march=x86-64;-mno-sse3;-mno-avx;${DCAPTURE_ALIGN_FLAG}")
        set_source_files_properties(src/core/bgra_sse41.cpp PROPERTIES
            COMPILE_OPTIONS "-march=x86-64;-msse4.1;-mno-avx;${DCAPTURE_ALIGN_FLAG}")
        set_source_files_properties(src/core/bgra_avx2.cpp PROPERTIES
            COMPILE_OPTIONS "-march=x86-64;-mavx2;-mno-avx512f;${DCAPTURE_ALIGN_FLAG}")
        set_source_files_properties(src/core/bgra_avx512.cpp PROPERTIES
            COMPILE_OPTIONS "-march=x86-64;-mavx512f;-mavx512bw;-mavx512vl;${DCAPTURE_ALIGN_FLAG}")
    endif()
endif()

target_compile_features(dcapture PUBLIC cxx_std_23)
set_target_properties(dcapture PROPERTIES CXX_EXTENSIONS OFF)

target_include_directories(dcapture
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

if(DCAPTURE_ENABLE_PLATFORM_BACKENDS)
    target_compile_definitions(dcapture PRIVATE DCAPTURE_ENABLE_PLATFORM_BACKENDS=1)

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
        find_package(PkgConfig QUIET)

        # Header-only detection for runtime-loaded PipeWire / SPA (dlopen only, zero link dependency).
        # Use pkg-config include dirs as hints, then verify the required headers actually exist on disk.
        set(DCAPTURE_HAVE_PIPEWIRE_HEADERS 0)
        set(DCAPTURE_PW_HINTS "")
        if(PkgConfig_FOUND)
            pkg_check_modules(DCAPTURE_PW_PKG QUIET libpipewire-0.3)
            if(DCAPTURE_PW_PKG_FOUND AND DCAPTURE_PW_PKG_INCLUDE_DIRS)
                set(DCAPTURE_PW_HINTS ${DCAPTURE_PW_PKG_INCLUDE_DIRS})
            endif()
        endif()
        find_path(DCAPTURE_PW_INC
            NAMES pipewire/pipewire.h
            HINTS ${DCAPTURE_PW_HINTS}
            PATH_SUFFIXES pipewire-0.3
        )
        find_path(DCAPTURE_SPA_INC
            NAMES spa/param/video/format-utils.h
            HINTS ${DCAPTURE_PW_HINTS}
            PATH_SUFFIXES spa-0.2
        )
        if(DCAPTURE_PW_INC AND DCAPTURE_SPA_INC)
            target_include_directories(dcapture SYSTEM PRIVATE "${DCAPTURE_PW_INC}" "${DCAPTURE_SPA_INC}")
            set(DCAPTURE_HAVE_PIPEWIRE_HEADERS 1)
            message(STATUS "dcapture: PipeWire/SPA headers verified (runtime dlopen only)")
        else()
            message(STATUS "dcapture: PipeWire/SPA headers not found; building PipeWire runtime stub")
        endif()
        target_compile_definitions(dcapture PRIVATE DCAPTURE_HAVE_PIPEWIRE_HEADERS=${DCAPTURE_HAVE_PIPEWIRE_HEADERS})

        # Header-only detection for runtime-loaded D-Bus (dlopen only, zero link dependency).
        set(DCAPTURE_HAVE_DBUS_HEADERS 0)
        set(DCAPTURE_DBUS_HINTS "")
        if(PkgConfig_FOUND)
            pkg_check_modules(DCAPTURE_DBUS_PKG QUIET dbus-1)
            if(DCAPTURE_DBUS_PKG_FOUND AND DCAPTURE_DBUS_PKG_INCLUDE_DIRS)
                set(DCAPTURE_DBUS_HINTS ${DCAPTURE_DBUS_PKG_INCLUDE_DIRS})
            endif()
        endif()
        set(DCAPTURE_DBUS_ARCH_PATHS
            /usr/lib/dbus-1.0/include
            /usr/lib64/dbus-1.0/include
        )
        if(CMAKE_LIBRARY_ARCHITECTURE)
            list(APPEND DCAPTURE_DBUS_ARCH_PATHS
                "/usr/lib/${CMAKE_LIBRARY_ARCHITECTURE}/dbus-1.0/include"
            )
        endif()
        if(CMAKE_INSTALL_LIBDIR)
            list(APPEND DCAPTURE_DBUS_ARCH_PATHS
                "/usr/${CMAKE_INSTALL_LIBDIR}/dbus-1.0/include"
            )
        endif()
        find_path(DCAPTURE_DBUS_INC
            NAMES dbus/dbus.h
            HINTS ${DCAPTURE_DBUS_HINTS}
            PATH_SUFFIXES dbus-1.0
        )
        find_path(DCAPTURE_DBUS_ARCH_INC
            NAMES dbus/dbus-arch-deps.h
            HINTS ${DCAPTURE_DBUS_HINTS} ${DCAPTURE_DBUS_ARCH_PATHS}
            PATH_SUFFIXES
                dbus-1.0/include
                "${CMAKE_LIBRARY_ARCHITECTURE}/dbus-1.0/include"
        )
        if(DCAPTURE_DBUS_INC AND DCAPTURE_DBUS_ARCH_INC)
            target_include_directories(dcapture SYSTEM PRIVATE "${DCAPTURE_DBUS_INC}" "${DCAPTURE_DBUS_ARCH_INC}")
            set(DCAPTURE_HAVE_DBUS_HEADERS 1)
            message(STATUS "dcapture: D-Bus headers verified (runtime dlopen only)")
        else()
            message(STATUS "dcapture: D-Bus headers not found; building D-Bus runtime stub")
        endif()
        target_compile_definitions(dcapture PRIVATE DCAPTURE_HAVE_DBUS_HEADERS=${DCAPTURE_HAVE_DBUS_HEADERS})

        # Header-only detection for runtime-loaded X11 + XFixes + XShm + XRandR (dlopen only).
        set(DCAPTURE_HAVE_X11_HEADERS 0)
        find_path(DCAPTURE_X11_INC NAMES X11/Xlib.h)
        find_path(DCAPTURE_XFIXES_INC NAMES X11/extensions/Xfixes.h HINTS ${DCAPTURE_X11_INC})
        find_path(DCAPTURE_XSHM_INC NAMES X11/extensions/XShm.h HINTS ${DCAPTURE_X11_INC})
        find_path(DCAPTURE_XRANDR_INC NAMES X11/extensions/Xrandr.h HINTS ${DCAPTURE_X11_INC})
        if(DCAPTURE_X11_INC AND DCAPTURE_XFIXES_INC AND DCAPTURE_XSHM_INC AND DCAPTURE_XRANDR_INC)
            target_include_directories(dcapture SYSTEM PRIVATE
                "${DCAPTURE_X11_INC}"
                "${DCAPTURE_XFIXES_INC}"
                "${DCAPTURE_XSHM_INC}"
                "${DCAPTURE_XRANDR_INC}"
            )
            set(DCAPTURE_HAVE_X11_HEADERS 1)
            message(STATUS "dcapture: X11/XFixes/XShm/XRandR headers verified (runtime dlopen only)")
        else()
            message(STATUS "dcapture: X11 extension headers incomplete; building X11 runtime stub")
        endif()
        target_compile_definitions(dcapture PRIVATE DCAPTURE_HAVE_X11_HEADERS=${DCAPTURE_HAVE_X11_HEADERS})

        # Header-only detection for runtime-loaded EGL / GBM / libdrm modifier queries (dlopen only).
        set(DCAPTURE_HAVE_EGL_GBM_HEADERS 0)
        find_path(DCAPTURE_EGL_INC NAMES EGL/egl.h)
        find_path(DCAPTURE_EGLEXT_INC NAMES EGL/eglext.h)
        find_path(DCAPTURE_GBM_INC NAMES gbm.h)
        find_path(DCAPTURE_DRM_INC NAMES drm_fourcc.h PATH_SUFFIXES libdrm drm)
        if(DCAPTURE_EGL_INC AND DCAPTURE_EGLEXT_INC AND DCAPTURE_GBM_INC)
            target_include_directories(dcapture SYSTEM PRIVATE
                "${DCAPTURE_EGL_INC}"
                "${DCAPTURE_EGLEXT_INC}"
                "${DCAPTURE_GBM_INC}"
            )
            if(DCAPTURE_DRM_INC)
                target_include_directories(dcapture SYSTEM PRIVATE "${DCAPTURE_DRM_INC}")
            endif()
            set(DCAPTURE_HAVE_EGL_GBM_HEADERS 1)
            message(STATUS "dcapture: EGL/GBM headers verified (runtime dlopen only)")
        else()
            message(STATUS "dcapture: EGL/GBM headers incomplete; DRM modifier query fallback enabled")
        endif()
        target_compile_definitions(dcapture PRIVATE DCAPTURE_HAVE_EGL_GBM_HEADERS=${DCAPTURE_HAVE_EGL_GBM_HEADERS})

        target_link_libraries(dcapture PRIVATE dl pthread)
    elseif(WIN32)
        target_link_libraries(dcapture PRIVATE
            d3d11
            dxgi
            dwmapi
            gdi32
            user32
            ole32
            runtimeobject
            windowsapp
        )
    elseif(APPLE)
        target_include_directories(dcapture SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/syphon")
        target_compile_definitions(dcapture PRIVATE DCAPTURE_HAVE_SYPHON=1)
        set_source_files_properties(src/backends/macos/syphon_sink.mm PROPERTIES
            COMPILE_OPTIONS "-fobjc-arc"
        )
        target_link_libraries(dcapture PRIVATE
            "-framework Cocoa"
            "-framework CoreFoundation"
            "-framework CoreGraphics"
            "-framework CoreMedia"
            "-framework CoreVideo"
            "-framework Foundation"
            "-framework IOSurface"
            "-weak_framework ScreenCaptureKit"
        )
    endif()
else()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
        target_link_libraries(dcapture PRIVATE pthread)
    endif()
endif()

function(dcapture_apply_flags target propagate_sanitizer_link)
    if(WIN32)
        target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4)
        if(NOT DCAPTURE_ENABLE_RTTI)
            target_compile_options(${target} PRIVATE /GR-)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        if(NOT DCAPTURE_ENABLE_RTTI)
            target_compile_options(${target} PRIVATE -fno-rtti)
        endif()
        if(DCAPTURE_ENABLE_SANITIZERS)
            target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
            if(propagate_sanitizer_link)
                target_link_options(${target} PUBLIC -fsanitize=address,undefined)
            else()
                target_link_options(${target} PRIVATE -fsanitize=address,undefined)
            endif()
        elseif(DCAPTURE_ENABLE_TSAN)
            target_compile_options(${target} PRIVATE -fsanitize=thread -fno-omit-frame-pointer -g)
            if(propagate_sanitizer_link)
                target_link_options(${target} PUBLIC -fsanitize=thread)
            else()
                target_link_options(${target} PRIVATE -fsanitize=thread)
            endif()
        endif()
    endif()
endfunction()

dcapture_apply_flags(dcapture TRUE)

if(DCAPTURE_BUILD_VCAM_WIN)
    if(WIN32)
        add_library(dcapture_vcam SHARED
            extras/vcam_win/dcapture_vcam.cpp
            extras/vcam_win/dcapture_vcam.def
        )
        target_compile_features(dcapture_vcam PRIVATE cxx_std_23)
        set_target_properties(dcapture_vcam PROPERTIES
            CXX_EXTENSIONS OFF
            PREFIX ""
            OUTPUT_NAME "dcapture_vcam"
        )
        target_include_directories(dcapture_vcam PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(dcapture_vcam PRIVATE
            ole32
            oleaut32
            strmiids
            uuid
            advapi32
            user32
        )
        dcapture_apply_flags(dcapture_vcam FALSE)
    else()
        message(STATUS "dcapture: DCAPTURE_BUILD_VCAM_WIN is Windows-only; skipping dcapture_vcam target")
    endif()
endif()

if(DCAPTURE_INSTALL)
    install(TARGETS dcapture
        EXPORT dcaptureTargets
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    )
    install(DIRECTORY include/dcapture DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
    install(EXPORT dcaptureTargets
        FILE dcaptureTargets.cmake
        NAMESPACE dcapture::
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/dcapture"
    )
    configure_package_config_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/dcaptureConfig.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/dcaptureConfig.cmake"
        INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/dcapture"
    )
    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/dcaptureConfigVersion.cmake"
        VERSION "${PROJECT_VERSION}"
        COMPATIBILITY SameMajorVersion
    )
    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/dcaptureConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/dcaptureConfigVersion.cmake"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/dcapture"
    )
endif()

if(DCAPTURE_BUILD_TESTS)
    enable_testing()

    set(DCAPTURE_TESTS
        test_bgra
        test_pacing
        test_capture_loop
        virtual_camera_test
    )

    if(DCAPTURE_ENABLE_PLATFORM_BACKENDS AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID
       AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_linux_backend.cpp")
        list(APPEND DCAPTURE_TESTS test_linux_backend)
        if(DCAPTURE_HAVE_X11_HEADERS AND PkgConfig_FOUND AND NOT CMAKE_CROSSCOMPILING)
            find_program(DCAPTURE_XVFB_RUN xvfb-run)
            find_program(DCAPTURE_XAUTH xauth)
            pkg_check_modules(DCAPTURE_X11_TEST QUIET IMPORTED_TARGET x11 xdamage)
            if(DCAPTURE_XVFB_RUN AND DCAPTURE_XAUTH AND DCAPTURE_X11_TEST_FOUND)
                list(APPEND DCAPTURE_TESTS test_x11_capture)
            endif()
        endif()
    endif()

    foreach(test_name IN LISTS DCAPTURE_TESTS)
        add_executable(${test_name} tests/${test_name}.cpp)
        target_link_libraries(${test_name} PRIVATE dcapture::dcapture)
        target_compile_features(${test_name} PRIVATE cxx_std_23)
        set_target_properties(${test_name} PROPERTIES CXX_EXTENSIONS OFF)
        dcapture_apply_flags(${test_name} FALSE)
        set(test_command ${test_name})
        if(DCAPTURE_ENABLE_TSAN AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING)
            set(test_command "${CMAKE_COMMAND}" "-DTEST_PROGRAM=$<TARGET_FILE:${test_name}>"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_tsan.cmake")
        endif()
        if(test_name STREQUAL "test_x11_capture")
            target_link_libraries(test_x11_capture PRIVATE PkgConfig::DCAPTURE_X11_TEST)
            target_link_options(test_x11_capture PRIVATE "LINKER:--wrap=dlsym")
            if(NOT DCAPTURE_ENABLE_TSAN)
                set(test_command "$<TARGET_FILE:${test_name}>")
            endif()
            list(PREPEND test_command "${DCAPTURE_XVFB_RUN}" -a -s "-screen 0 640x480x24 -extension Composite")
        endif()
        add_test(NAME ${test_name} COMMAND ${test_command})
        set_tests_properties(${test_name} PROPERTIES TIMEOUT 30)
    endforeach()

    target_include_directories(test_bgra PRIVATE src)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64|x64)$"
            AND NOT CMAKE_OSX_ARCHITECTURES MATCHES "arm64" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
        target_compile_definitions(test_bgra PRIVATE DCAPTURE_HAVE_AVX2)
    endif()
    target_include_directories(virtual_camera_test PRIVATE src)
    add_executable(bench_bgra EXCLUDE_FROM_ALL tests/bench_bgra.cpp)
    target_include_directories(bench_bgra PRIVATE src)
    target_link_libraries(bench_bgra PRIVATE dcapture::dcapture)
    dcapture_apply_flags(bench_bgra FALSE)

    if(DCAPTURE_ENABLE_SANITIZERS AND TARGET test_linux_backend)
        set_tests_properties(test_linux_backend PROPERTIES
            ENVIRONMENT "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/lsan.supp"
        )
    endif()

    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_FOUND)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_OBJDUMP AND CMAKE_BUILD_TYPE STREQUAL "Release"
                AND NOT DCAPTURE_ENABLE_SANITIZERS AND NOT DCAPTURE_ENABLE_TSAN
                AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64|aarch64|arm64)$")
            add_test(NAME bgra_isa COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_bgra_isa.py" "${CMAKE_OBJDUMP}" "$<TARGET_FILE:dcapture>")
        endif()
        execute_process(
            COMMAND "${Python3_EXECUTABLE}" -c "import z3"
            RESULT_VARIABLE DCAPTURE_Z3_STATUS
            OUTPUT_QUIET ERROR_QUIET
        )
        if(DCAPTURE_Z3_STATUS EQUAL 0)
            add_test(
                NAME z3_formal_verification
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/formal/verify_dcapture_z3.py"
            )
            set_tests_properties(z3_formal_verification PROPERTIES TIMEOUT 180)
        elseif(DCAPTURE_REQUIRE_Z3)
            message(FATAL_ERROR "DCAPTURE_REQUIRE_Z3=ON but Python z3 module is not available")
        endif()
    elseif(DCAPTURE_REQUIRE_Z3)
        message(FATAL_ERROR "DCAPTURE_REQUIRE_Z3=ON but Python3 interpreter is not available")
    endif()
endif()
