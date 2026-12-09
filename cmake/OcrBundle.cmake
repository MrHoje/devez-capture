include(FetchContent)

if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
set(ocr_assets "${CMAKE_CURRENT_SOURCE_DIR}/assets/ocr")
set(ocr_model_hashes "")
foreach(asset det.onnx rec.onnx alphabet.txt)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ocr_assets}/${asset}")
    file(SHA256 "${ocr_assets}/${asset}" digest)
    string(APPEND ocr_model_hashes " ${digest}")
endforeach()

set(ocr_ort_version 1.32.0)
FetchContent_Declare(ocr_ort
    URL "https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime/${ocr_ort_version}/microsoft.ml.onnxruntime.${ocr_ort_version}.nupkg"
    DOWNLOAD_NAME onnxruntime.zip
    URL_HASH SHA256=a9150bc2992cbbb6722070da9910e1ffa989a8bfc67bdd5bb8e745ca755641db
    SOURCE_SUBDIR build/native/include)
FetchContent_MakeAvailable(ocr_ort)
set(ocr_ort_native "${ocr_ort_SOURCE_DIR}/runtimes/win-x64/native")

# Build the two CPU-only OpenCV modules used to resize and locate text.
set(BUILD_LIST core,imgproc CACHE STRING "")
set(BUILD_SHARED_LIBS OFF CACHE BOOL "")
set(BUILD_WITH_STATIC_CRT ON CACHE BOOL "")
foreach(feature BUILD_TESTS BUILD_PERF_TESTS BUILD_EXAMPLES BUILD_opencv_apps WITH_IPP WITH_ITT
                WITH_OPENCL WITH_ADE WITH_FFMPEG WITH_MSMF WITH_PROTOBUF WITH_EIGEN WITH_LAPACK)
    set(${feature} OFF CACHE BOOL "")
endforeach()
FetchContent_Declare(opencv
    URL https://codeload.github.com/opencv/opencv/tar.gz/refs/tags/4.13.0
    URL_HASH SHA256=1d40ca017ea51c533cf9fd5cbde5b5fe7ae248291ddf2af99d4c17cf8e13017d)
FetchContent_MakeAvailable(opencv)

set(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS_SKIP TRUE)
include(InstallRequiredSystemLibraries)
foreach(dll msvcp140 msvcp140_1 vcruntime140 vcruntime140_1)
    find_file(ocr_${dll} NAMES "${dll}.dll"
        PATHS "${MSVC_REDIST_DIR}/x64/Microsoft.VC143.CRT" NO_DEFAULT_PATH REQUIRED)
endforeach()

configure_file(ocr_bundle.rc.in ocr_bundle.rc @ONLY)
set(ocr_rc "${CMAKE_CURRENT_BINARY_DIR}/ocr_bundle.rc")
set_source_files_properties("${ocr_rc}" PROPERTIES OBJECT_DEPENDS
    "${ocr_assets}/det.onnx;${ocr_assets}/rec.onnx;${ocr_assets}/alphabet.txt;${ocr_ort_native}/onnxruntime.dll;${ocr_ort_native}/onnxruntime_providers_shared.dll;${ocr_msvcp140};${ocr_msvcp140_1};${ocr_vcruntime140};${ocr_vcruntime140_1}")

add_library(DevezCaptureOcr MODULE "${ocr_rc}")
set_target_properties(DevezCaptureOcr PROPERTIES LINKER_LANGUAGE CXX
    OUTPUT_NAME "DevezCapture.Ocr" RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
target_link_options(DevezCaptureOcr PRIVATE /NOENTRY /MANIFEST:NO /Brepro)

set(ocr_generated "${CMAKE_CURRENT_BINARY_DIR}/ocr-generated/$<CONFIG>")
set(ocr_hash_header "${ocr_generated}/ocr_hash.h")
add_custom_command(OUTPUT "${ocr_hash_header}"
    COMMAND "${CMAKE_COMMAND}" "-Dbundle=$<TARGET_FILE:DevezCaptureOcr>" "-Dheader=${ocr_hash_header}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/OcrHash.cmake"
    DEPENDS DevezCaptureOcr "${CMAKE_CURRENT_SOURCE_DIR}/cmake/OcrHash.cmake"
    VERBATIM)
add_custom_target(DevezCaptureOcrHash DEPENDS "${ocr_hash_header}")

function(devez_link_ocr target)
    add_dependencies(${target} DevezCaptureOcrHash)
    target_sources(${target} PRIVATE ocr_onnx.cpp ocr_runtime.cpp integrity.cpp)
    set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
    target_include_directories(${target} PRIVATE "${ocr_generated}")
    target_include_directories(${target} SYSTEM PRIVATE "${ocr_ort_SOURCE_DIR}/build/native/include"
        "${opencv_SOURCE_DIR}/modules/core/include" "${opencv_SOURCE_DIR}/modules/imgproc/include"
        "${CMAKE_BINARY_DIR}")
    target_link_libraries(${target} PRIVATE opencv_core opencv_imgproc shell32)
    target_compile_definitions(${target} PRIVATE DEVEZ_ORT_VERSION="${ocr_ort_version}")
endfunction()
