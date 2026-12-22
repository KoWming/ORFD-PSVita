cmake_minimum_required(VERSION 3.16)
project(orfd_recomp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(ORFD_GEN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.work-data/recomp/gen" CACHE PATH "Local generated lifted modules directory")
option(ORFD_BUILD_VITA "Build PS Vita ARM32 vita2d GPU VPK target" OFF)
option(ORFD_USE_CLEAN_OUTER_MODULES "Replace OPENING/ORTITLE/ENDING with 100% clean-room C++17 modules" OFF)

add_library(orfd_recomp_runtime STATIC
    runtime/orfd_vga.cpp
    runtime/orfd_audio.cpp
    runtime/orfd_hal.cpp
    runtime/orfd_interp_fallback.cpp
)
target_include_directories(orfd_recomp_runtime PUBLIC runtime)
if(ORFD_BUILD_VITA)
    target_compile_options(orfd_recomp_runtime PRIVATE -O3 -mcpu=cortex-a9 -mtune=cortex-a9 -mfpu=neon -mfloat-abi=hard -fomit-frame-pointer -Wall -Wextra -Wno-unused-parameter)
else()
    target_compile_options(orfd_recomp_runtime PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter)
endif()

# Clean-room outer replacement modules (100% clean-room C++17 with self-contained codecs)
add_library(orfd_recomp_clean STATIC
    clean_modules/clean_title.cpp
    clean_modules/clean_opening.cpp
    clean_modules/clean_ending.cpp
    codecs/src/gem.cpp
    codecs/src/font.cpp
    codecs/src/canvas.cpp
    codecs/src/text.cpp
)
target_include_directories(orfd_recomp_clean PUBLIC runtime codecs/include)
target_link_libraries(orfd_recomp_clean PUBLIC orfd_recomp_runtime)
if(ORFD_BUILD_VITA)
    target_compile_options(orfd_recomp_clean PRIVATE -O3 -mcpu=cortex-a9 -mtune=cortex-a9 -mfpu=neon -mfloat-abi=hard -fomit-frame-pointer -Wall -Wextra -Wno-unused-parameter)
else()
    target_compile_options(orfd_recomp_clean PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter)
endif()

set(ORFD_LIFTED_SOURCES
    "${ORFD_GEN_DIR}/mod_opening.cpp"
    "${ORFD_GEN_DIR}/mod_ortitle.cpp"
    "${ORFD_GEN_DIR}/mod_ending.cpp"
    "${ORFD_GEN_DIR}/mod_orfield.cpp"
    "${ORFD_GEN_DIR}/mod_orbtl.cpp"
    "${ORFD_GEN_DIR}/mod_sfight.cpp"
    "${ORFD_GEN_DIR}/mod_nekorun.cpp"
)

add_library(orfd_recomp_modules STATIC ${ORFD_LIFTED_SOURCES})
target_link_libraries(orfd_recomp_modules PUBLIC orfd_recomp_runtime)
set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG" CACHE STRING "" FORCE)
if(ORFD_BUILD_VITA)
    target_compile_options(orfd_recomp_modules PRIVATE -O1 -mcpu=cortex-a9 -mtune=cortex-a9 -mfpu=neon -mfloat-abi=hard -fomit-frame-pointer -Wno-unused-label -Wno-unused-variable -Wno-unused-parameter)
else()
    target_compile_options(orfd_recomp_modules PRIVATE -O1 -Wno-unused-label -Wno-unused-variable -Wno-unused-parameter)
endif()

# Dedicated -O2 library for hot segment 0x1000 (tile/sprite/font/LZSS engines of ORFIELD & ORBTL)
set(ORFD_HOT_SOURCES
    "${ORFD_GEN_DIR}/mod_orfield_hot.cpp"
    "${ORFD_GEN_DIR}/mod_orbtl_hot.cpp"
)
add_library(orfd_recomp_hot STATIC ${ORFD_HOT_SOURCES})
target_link_libraries(orfd_recomp_hot PUBLIC orfd_recomp_runtime)
if(ORFD_BUILD_VITA)
    target_compile_options(orfd_recomp_hot PRIVATE -O2 -mcpu=cortex-a9 -mtune=cortex-a9 -mfpu=neon -mfloat-abi=hard -fomit-frame-pointer -Wno-unused-label -Wno-unused-variable -Wno-unused-parameter)
else()
    target_compile_options(orfd_recomp_hot PRIVATE -O2 -Wno-unused-label -Wno-unused-variable -Wno-unused-parameter)
endif()
target_link_libraries(orfd_recomp_modules PUBLIC orfd_recomp_hot)

if(ORFD_BUILD_VITA)
    if(NOT VITA)
        message(FATAL_ERROR "ORFD_BUILD_VITA requires VitaSDK vita.toolchain.cmake")
    endif()
    add_executable(orfd-recomp-vita platform/vita/main_vita.cpp)
    target_compile_options(orfd-recomp-vita PRIVATE -O3 -mcpu=cortex-a9 -mtune=cortex-a9 -mfpu=neon -mfloat-abi=hard -fomit-frame-pointer)
    target_link_libraries(orfd-recomp-vita PRIVATE
        orfd_recomp_clean
        orfd_recomp_modules
        orfd_recomp_runtime
        vita2d
        SceDisplay_stub
        SceGxm_stub
        SceSysmodule_stub
        SceCommonDialog_stub
        ScePgf_stub
        ScePvf_stub
        SceCtrl_stub
        SceAudio_stub
        SceSysmem_stub
        SceIofilemgr_stub
        SceLibKernel_stub
        SceProcessmgr_stub
        SceRtc_stub
        ScePower_stub
        SceAppMgr_stub
        m
    )
    target_link_options(orfd-recomp-vita PRIVATE
        "-Wl,--defsym=__sce_headroom=0x10000"
        "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/orfd-recomp-vita.map"
    )
    if(EXISTS "${VITASDK}/share/vita.cmake")
        include("${VITASDK}/share/vita.cmake")
        set(_ORFD_DEFAULT_APP_VER "01.00")
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../VERSION")
            file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../VERSION" _ORFD_VER_LINES LIMIT_COUNT 1)
            list(GET _ORFD_VER_LINES 0 _ORFD_VER_STR)
            if(_ORFD_VER_STR MATCHES "^([0-9]+)\\.([0-9]+)")
                set(_ORFD_MAJ "${CMAKE_MATCH_1}")
                set(_ORFD_MIN "${CMAKE_MATCH_2}")
                if(_ORFD_MAJ LESS 10)
                    set(_ORFD_MAJ "0${_ORFD_MAJ}")
                endif()
                if(_ORFD_MIN LESS 10)
                    set(_ORFD_MIN "0${_ORFD_MIN}")
                endif()
                set(_ORFD_DEFAULT_APP_VER "${_ORFD_MAJ}.${_ORFD_MIN}")
            endif()
        endif()
        set(ORFD_APP_VER "${_ORFD_DEFAULT_APP_VER}" CACHE STRING "PS Vita param.sfo APP_VER (XX.YY)")
        vita_create_self(eboot.bin orfd-recomp-vita)
        vita_create_vpk(ORFD_RECOMP.vpk ORFD00002 eboot.bin
            VERSION "${ORFD_APP_VER}" NAME "天晴传·伏龙之章"
        )
        # Inject clean-room LiveArea assets via space-safe Python post-build step
        # (VitaSDK's vita.cmake FILE macro splits unquoted paths containing spaces).
        add_custom_command(TARGET ORFD_RECOMP.vpk-vpk POST_BUILD
            COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/pack_livearea.py"
                "${CMAKE_CURRENT_BINARY_DIR}/ORFD_RECOMP.vpk"
                "${CMAKE_CURRENT_SOURCE_DIR}/platform/vita/sce_sys"
            COMMENT "Packing clean-room sce_sys LiveArea assets into ORFD_RECOMP.vpk"
        )
    endif()
else()
    add_executable(orfd-recomp-desktop platform/desktop/main_desktop.cpp)
    target_link_libraries(orfd-recomp-desktop PRIVATE orfd_recomp_clean orfd_recomp_modules orfd_recomp_runtime pthread)
endif()
if(ORFD_USE_CLEAN_OUTER_MODULES)
    if(ORFD_BUILD_VITA)
        target_compile_definitions(orfd-recomp-vita PRIVATE ORFD_USE_CLEAN_OUTER_MODULES=1)
    else()
        target_compile_definitions(orfd-recomp-desktop PRIVATE ORFD_USE_CLEAN_OUTER_MODULES=1)
    endif()
endif()
