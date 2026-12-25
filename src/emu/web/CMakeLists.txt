# SPDX-License-Identifier: GPL-3.0-or-later

set(EKA2L1_WEB_PRELOAD_DIR "${CMAKE_CURRENT_BINARY_DIR}/preload")

# Assemble runtime resources into a clean preload staging directory at build time:
#   /resources/         -> GLES shaders (with Web swizzle sprite fragment overrides) + defaultbank.sf2
#   /resources/upscale/ -> upscale fragment shaders
#   /patch/             -> prebuilt Symbian HLE patch DLLs and .map files
#   /resources/fonts/   -> open-license CJK fallback font (attached to all ROM faces by FBS)
set(EKA2L1_WEB_FALLBACK_FONT "${CMAKE_SOURCE_DIR}/src/emu/web/resources/fonts/DroidSansFallbackFull.ttf.gz")
file(GLOB EKA2L1_WEB_GLES_SHADERS "${CMAKE_SOURCE_DIR}/src/emu/drivers/resources/gles/*")
file(GLOB EKA2L1_WEB_SWIZZLE_SHADERS CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/emu/drivers/resources/web/*.frag")
file(GLOB EKA2L1_WEB_UPSCALE_SHADERS CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/src/emu/drivers/resources/upscale/*.frag"
    "${CMAKE_SOURCE_DIR}/src/emu/drivers/resources/web/upscale/*.frag")
file(GLOB EKA2L1_WEB_PATCH_FILES
    "${CMAKE_SOURCE_DIR}/src/patch/*/group/*.dll"
    "${CMAKE_SOURCE_DIR}/src/patch/*/group/*.map")

add_custom_target(eka2l1-web-assets
    COMMAND ${CMAKE_COMMAND} -E rm -rf "${EKA2L1_WEB_PRELOAD_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EKA2L1_WEB_PRELOAD_DIR}/resources/upscale"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EKA2L1_WEB_PRELOAD_DIR}/resources/fonts"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EKA2L1_WEB_PRELOAD_DIR}/patch"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EKA2L1_WEB_PRELOAD_DIR}/compat"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${EKA2L1_WEB_GLES_SHADERS}
        "${CMAKE_SOURCE_DIR}/src/emu/drivers/resources/defaultbank.sf2"
        "${EKA2L1_WEB_PRELOAD_DIR}/resources/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${EKA2L1_WEB_SWIZZLE_SHADERS}
        "${EKA2L1_WEB_PRELOAD_DIR}/resources/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${EKA2L1_WEB_UPSCALE_SHADERS}
        "${EKA2L1_WEB_PRELOAD_DIR}/resources/upscale/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EKA2L1_WEB_FALLBACK_FONT}"
        "${EKA2L1_WEB_PRELOAD_DIR}/resources/fonts/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${EKA2L1_WEB_PATCH_FILES}
        "${EKA2L1_WEB_PRELOAD_DIR}/patch/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/miscs/compat/panicBlackList.json"
        "${EKA2L1_WEB_PRELOAD_DIR}/compat/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/miscs/panic/panic.json"
        "${EKA2L1_WEB_PRELOAD_DIR}/panic.json"
    COMMENT "Staging EKA2L1 Web preload assets (shaders, SoundFont, HLE patches, fallback CJK font, compat tables)")

add_executable(eka2l1-web
    session.h
    content_fs.cpp
    dialogs.cpp
    main.cpp)

add_dependencies(eka2l1-web eka2l1-web-assets)

target_include_directories(eka2l1-web SYSTEM PRIVATE
    "${EMSCRIPTEN_ROOT_PATH}/system/lib/wasmfs")

target_include_directories(eka2l1-web PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/src/emu/common/include"
    "${CMAKE_SOURCE_DIR}/src/emu/config/include"
    "${CMAKE_SOURCE_DIR}/src/emu/cpu/include"
    "${CMAKE_SOURCE_DIR}/src/emu/dispatch/include"
    "${CMAKE_SOURCE_DIR}/src/emu/drivers/include"
    "${CMAKE_SOURCE_DIR}/src/emu/kernel/include"
    "${CMAKE_SOURCE_DIR}/src/emu/package/include"
    "${CMAKE_SOURCE_DIR}/src/emu/services/include"
    "${CMAKE_SOURCE_DIR}/src/emu/system/include"
    "${CMAKE_SOURCE_DIR}/src/emu/utils/include"
    "${CMAKE_SOURCE_DIR}/src/emu/vfs/include")

target_link_libraries(eka2l1-web PRIVATE
    epoc
    epockern
    epocservs
    epocpkg
    epocio
    epocutils
    epocmem
    epocloader
    epocdispatch
    cpu
    drivers
    config
    common
    scripting
    glm)

set_target_properties(eka2l1-web PROPERTIES
    OUTPUT_NAME "eka2l1"
    SUFFIX ".mjs")

target_link_options(eka2l1-web PRIVATE
    "-msimd128"
    "-sMODULARIZE=1"
    "-sEXPORT_ES6=1"
    "-sINCOMING_MODULE_JS_API=canvas,locateFile,mainScriptUrlOrBlob,wasmBinary,print,printErr,onAbort,preRun,postRun,onRuntimeInitialized,noExitRuntime,setStatus"
    "-sENVIRONMENT=web,worker"
    "-sPTHREAD_POOL_SIZE=6"
    "-sOFFSCREENCANVAS_SUPPORT=1"
    "-sOFFSCREENCANVASES_TO_PTHREAD=#canvas"
    "-sUSE_WEBGL2=1"
    "-sFULL_ES3=1"
    "-sMAX_WEBGL_VERSION=2"
    "-sMIN_WEBGL_VERSION=2"
    "-sALLOW_MEMORY_GROWTH=1"
    "-sALLOW_TABLE_GROWTH=1"
    "-sINITIAL_MEMORY=134217728"
    "-sMAXIMUM_MEMORY=2147483648"
    "-sSTACK_SIZE=2097152"
    "-sWASMFS"
    "-sFORCE_FILESYSTEM=1"
    "--post-js" "${CMAKE_CURRENT_SOURCE_DIR}/wasmfs_compat.js"
    "-sEXIT_RUNTIME=0"
    "-sNO_EXIT_RUNTIME=1"
    "-sEXPORTED_FUNCTIONS=[\"_malloc\",\"_free\"]"
    "-sEXPORTED_RUNTIME_METHODS=[\"FS\",\"UTF8ToString\",\"stringToUTF8\",\"lengthBytesUTF8\",\"HEAP8\",\"HEAPU8\",\"HEAPF32\",\"ccall\",\"cwrap\"]"
    "--preload-file" "${EKA2L1_WEB_PRELOAD_DIR}@/")

set_property(TARGET eka2l1-web APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/wasmfs_compat.js"
    "${EKA2L1_WEB_FALLBACK_FONT}")
