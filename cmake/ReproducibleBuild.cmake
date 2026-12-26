# Deterministic / reproducible build flags so identical source commits built
# with the same toolchain produce bit-for-bit identical binaries and static
# archives regardless of build directory or clock.

get_property(_repro_global_configured GLOBAL PROPERTY DRISCORD_REPRODUCIBLE_BUILD_CONFIGURED)
if(_DRISCORD_REPRODUCIBLE_BUILD_CONFIGURED OR _repro_global_configured)
    unset(_repro_global_configured)
    return()
endif()
unset(_repro_global_configured)

set(_repro_default ON)
if(DEFINED DRISCORD_REPRODUCIBLE_BUILD)
    set(_repro_default "${DRISCORD_REPRODUCIBLE_BUILD}")
endif()
option(REPRODUCIBLE_BUILD "Enable deterministic/reproducible build flags" ${_repro_default})
unset(_repro_default)

if(NOT REPRODUCIBLE_BUILD)
    return()
endif()

set(_DRISCORD_REPRODUCIBLE_BUILD_CONFIGURED TRUE CACHE INTERNAL "")
set_property(GLOBAL PROPERTY DRISCORD_REPRODUCIBLE_BUILD_CONFIGURED TRUE)

include(CheckLinkerFlag)
if(CMAKE_CXX_COMPILER_LOADED)
    include(CheckCXXCompilerFlag)
    set(_repro_compiler_id "${CMAKE_CXX_COMPILER_ID}")
    set(_repro_link_lang CXX)
    macro(_repro_check_compiler_flag flag var)
        check_cxx_compiler_flag("${flag}" ${var})
    endmacro()
else()
    include(CheckCCompilerFlag)
    set(_repro_compiler_id "${CMAKE_C_COMPILER_ID}")
    set(_repro_link_lang C)
    macro(_repro_check_compiler_flag flag var)
        check_c_compiler_flag("${flag}" ${var})
    endmacro()
endif()

# Probe compiler flags without requiring a full link step (important for
# cross-compilation and Emscripten toolchains).
set(_repro_saved_try_compile_type "${CMAKE_TRY_COMPILE_TARGET_TYPE}")
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

file(REAL_PATH "${CMAKE_SOURCE_DIR}" _repro_real_source_dir)
file(REAL_PATH "${CMAKE_BINARY_DIR}" _repro_real_binary_dir)

if(MSVC)
    if(_repro_compiler_id STREQUAL "Clang")
        # clang-cl + lld-link
        _repro_check_compiler_flag("-ffile-prefix-map=/a=/b" _REPRO_HAS_FILE_PREFIX_MAP)
        if(_REPRO_HAS_FILE_PREFIX_MAP)
            add_compile_options(
                "-ffile-prefix-map=${CMAKE_SOURCE_DIR}=/src"
                "-ffile-prefix-map=${CMAKE_BINARY_DIR}=/build")
            if(NOT _repro_real_source_dir STREQUAL CMAKE_SOURCE_DIR)
                add_compile_options("-ffile-prefix-map=${_repro_real_source_dir}=/src")
            endif()
            if(NOT _repro_real_binary_dir STREQUAL CMAKE_BINARY_DIR)
                add_compile_options("-ffile-prefix-map=${_repro_real_binary_dir}=/build")
            endif()
        else()
            _repro_check_compiler_flag("-fmacro-prefix-map=/a=/b" _REPRO_HAS_MACRO_PREFIX_MAP)
            if(_REPRO_HAS_MACRO_PREFIX_MAP)
                add_compile_options(
                    "-fmacro-prefix-map=${CMAKE_SOURCE_DIR}=/src"
                    "-fmacro-prefix-map=${CMAKE_BINARY_DIR}=/build")
                if(NOT _repro_real_source_dir STREQUAL CMAKE_SOURCE_DIR)
                    add_compile_options("-fmacro-prefix-map=${_repro_real_source_dir}=/src")
                endif()
                if(NOT _repro_real_binary_dir STREQUAL CMAKE_BINARY_DIR)
                    add_compile_options("-fmacro-prefix-map=${_repro_real_binary_dir}=/build")
                endif()
            endif()
            _repro_check_compiler_flag("-fdebug-prefix-map=/a=/b" _REPRO_HAS_DEBUG_PREFIX_MAP)
            if(_REPRO_HAS_DEBUG_PREFIX_MAP)
                add_compile_options(
                    "-fdebug-prefix-map=${CMAKE_SOURCE_DIR}=/src"
                    "-fdebug-prefix-map=${CMAKE_BINARY_DIR}=/build")
                if(NOT _repro_real_source_dir STREQUAL CMAKE_SOURCE_DIR)
                    add_compile_options("-fdebug-prefix-map=${_repro_real_source_dir}=/src")
                endif()
                if(NOT _repro_real_binary_dir STREQUAL CMAKE_BINARY_DIR)
                    add_compile_options("-fdebug-prefix-map=${_repro_real_binary_dir}=/build")
                endif()
            endif()
        endif()

        _repro_check_compiler_flag("-ffile-compilation-dir=/build" _REPRO_HAS_FILE_COMPILATION_DIR)
        if(_REPRO_HAS_FILE_COMPILATION_DIR)
            add_compile_options("-ffile-compilation-dir=/build")
        else()
            _repro_check_compiler_flag("-fdebug-compilation-dir=/build" _REPRO_HAS_DEBUG_COMPILATION_DIR)
            if(_REPRO_HAS_DEBUG_COMPILATION_DIR)
                add_compile_options("-fdebug-compilation-dir=/build")
            endif()
        endif()

        add_compile_options(/Brepro)
        # /Brepro zeroes the PE timestamp and emits a deterministic PDB GUID.
        add_link_options(/Brepro /PDBALTPATH:%_PDB%)
    else()
        # Pure MSVC (cl.exe + link.exe)
        add_compile_options(
            /experimental:deterministic
            "/pathmap:${CMAKE_SOURCE_DIR}=/src"
            "/pathmap:${CMAKE_BINARY_DIR}=/build")
        if(NOT _repro_real_source_dir STREQUAL CMAKE_SOURCE_DIR)
            add_compile_options("/pathmap:${_repro_real_source_dir}=/src")
        endif()
        if(NOT _repro_real_binary_dir STREQUAL CMAKE_BINARY_DIR)
            add_compile_options("/pathmap:${_repro_real_binary_dir}=/build")
        endif()
        add_link_options(/Brepro /PDBALTPATH:%_PDB%)
    endif()
else()
    # Clang / GCC / MinGW / Android / Emscripten
    _repro_check_compiler_flag("-ffile-prefix-map=/a=/b" _REPRO_HAS_FILE_PREFIX_MAP)
    if(_REPRO_HAS_FILE_PREFIX_MAP)
        add_compile_options(
            "-ffile-prefix-map=${CMAKE_SOURCE_DIR}=/src"
            "-ffile-prefix-map=${CMAKE_BINARY_DIR}=/build")
        if(NOT _repro_real_source_dir STREQUAL CMAKE_SOURCE_DIR)
            add_compile_options("-ffile-prefix-map=${_repro_real_source_dir}=/src")
        endif()
        if(NOT _repro_real_binary_dir STREQUAL CMAKE_BINARY_DIR)
            add_compile_options("-ffile-prefix-map=${_repro_real_binary_dir}=/build")
        endif()
    else()
        _repro_check_compiler_flag("-fdebug-prefix-map=/a=/b" _REPRO_HAS_DEBUG_PREFIX_MAP)
        if(_REPRO_HAS_DEBUG_PREFIX_MAP)
            add_compile_options(
                "-fdebug-prefix-map=${CMAKE_SOURCE_DIR}=/src"
                "-fdebug-prefix-map=${CMAKE_BINARY_DIR}=/build")
            if(NOT _repro_real_source_dir STREQUAL CMAKE_SOURCE_DIR)
                add_compile_options("-fdebug-prefix-map=${_repro_real_source_dir}=/src")
            endif()
            if(NOT _repro_real_binary_dir STREQUAL CMAKE_BINARY_DIR)
                add_compile_options("-fdebug-prefix-map=${_repro_real_binary_dir}=/build")
            endif()
        endif()
        _repro_check_compiler_flag("-fmacro-prefix-map=/a=/b" _REPRO_HAS_MACRO_PREFIX_MAP)
        if(_REPRO_HAS_MACRO_PREFIX_MAP)
            add_compile_options(
                "-fmacro-prefix-map=${CMAKE_SOURCE_DIR}=/src"
                "-fmacro-prefix-map=${CMAKE_BINARY_DIR}=/build")
            if(NOT _repro_real_source_dir STREQUAL CMAKE_SOURCE_DIR)
                add_compile_options("-fmacro-prefix-map=${_repro_real_source_dir}=/src")
            endif()
            if(NOT _repro_real_binary_dir STREQUAL CMAKE_BINARY_DIR)
                add_compile_options("-fmacro-prefix-map=${_repro_real_binary_dir}=/build")
            endif()
        endif()
    endif()

    _repro_check_compiler_flag("-ffile-compilation-dir=/build" _REPRO_HAS_FILE_COMPILATION_DIR)
    if(_REPRO_HAS_FILE_COMPILATION_DIR)
        add_compile_options("-ffile-compilation-dir=/build")
    else()
        _repro_check_compiler_flag("-fdebug-compilation-dir=/build" _REPRO_HAS_DEBUG_COMPILATION_DIR)
        if(_REPRO_HAS_DEBUG_COMPILATION_DIR)
            add_compile_options("-fdebug-compilation-dir=/build")
        endif()
    endif()
endif()

if(DEFINED _repro_saved_try_compile_type AND NOT _repro_saved_try_compile_type STREQUAL "")
    set(CMAKE_TRY_COMPILE_TARGET_TYPE "${_repro_saved_try_compile_type}")
else()
    unset(CMAKE_TRY_COMPILE_TARGET_TYPE)
endif()
unset(_repro_saved_try_compile_type)
unset(_repro_real_source_dir)
unset(_repro_real_binary_dir)
unset(_repro_compiler_id)

# Linker and archive determinism
if(APPLE)
    check_linker_flag(${_repro_link_lang} "LINKER:-reproducible" _REPRO_HAS_LD_REPRODUCIBLE)
    if(_REPRO_HAS_LD_REPRODUCIBLE)
        add_link_options("LINKER:-reproducible")
    else()
        check_linker_flag(${_repro_link_lang} "LINKER:-no_uuid" _REPRO_HAS_LD_NO_UUID)
        if(_REPRO_HAS_LD_NO_UUID)
            add_link_options("LINKER:-no_uuid")
        endif()
    endif()
elseif(NOT WIN32 AND NOT EMSCRIPTEN)
    # Linux / Android ELF: deterministic content-based build ID.
    add_link_options("-Wl,--build-id=sha1")

    # Deterministic static archives: zero member timestamps, UIDs, and GIDs.
    set(CMAKE_C_ARCHIVE_CREATE "<CMAKE_AR> qcD <TARGET> <LINK_FLAGS> <OBJECTS>")
    set(CMAKE_CXX_ARCHIVE_CREATE "<CMAKE_AR> qcD <TARGET> <LINK_FLAGS> <OBJECTS>")
    set(CMAKE_C_ARCHIVE_APPEND "<CMAKE_AR> qD <TARGET> <LINK_FLAGS> <OBJECTS>")
    set(CMAKE_CXX_ARCHIVE_APPEND "<CMAKE_AR> qD <TARGET> <LINK_FLAGS> <OBJECTS>")
    if(CMAKE_RANLIB AND NOT CMAKE_RANLIB STREQUAL ":")
        set(CMAKE_C_ARCHIVE_FINISH "<CMAKE_RANLIB> -D <TARGET>")
        set(CMAKE_CXX_ARCHIVE_FINISH "<CMAKE_RANLIB> -D <TARGET>")
    endif()
endif()

unset(_repro_link_lang)
