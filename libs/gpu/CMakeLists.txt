if (NOT DEFINED CMAKE_CUDA_ARCHITECTURES OR CMAKE_CUDA_ARCHITECTURES STREQUAL "")
    if (WIN32)
        # Cover Pascal (GTX 10), Turing (RTX 20), Ampere (A100/RTX 30), Ada (RTX 40) + PTX forward-compat (RTX 50+)
        set(CMAKE_CUDA_ARCHITECTURES "61;75;80;86;89")
    else()
        set(CMAKE_CUDA_ARCHITECTURES 86)
    endif()
endif()
if (NOT DEFINED CMAKE_CUDA_COMPILER AND NOT WIN32 AND EXISTS "/opt/cuda/bin/nvcc")
    set(CMAKE_CUDA_COMPILER "/opt/cuda/bin/nvcc")
endif()
enable_language(CUDA)
find_package(CUDAToolkit REQUIRED)
find_package(OpenGL REQUIRED)

if (MSVC)
    get_directory_property(_gpu_dir_opts COMPILE_OPTIONS)
    if (_gpu_dir_opts)
        list(TRANSFORM _gpu_dir_opts REPLACE "^(/.*)$" "$<$<COMPILE_LANGUAGE:C,CXX>:\\1>")
        set_directory_properties(PROPERTIES COMPILE_OPTIONS "${_gpu_dir_opts}")
    endif()
endif()

# Compile pure CUDA kernels in a standalone static target with NO Qt6/KF6/Krita
# dependencies so MSVC/Qt6 INTERFACE_COMPILE_OPTIONS (like bare /utf-8 or /EHsc)
# never leak into nvcc.exe on Windows.
add_library(kritagpu_kernels STATIC
    KisCudaKernels.cu
    KisGpuBlendKernels.cu
    KisGpuImageOpsKernels.cu
    KisGpuGmicKernels.cu
    KisGpuGmicPrimitivesKernels.cu
)

if (MSVC)
    set(_krita_cuda_compile_opts "--use_fast_math;-Xcompiler=/bigobj;-Xcompiler=/EHsc;-Xcompiler=/utf-8;-Xcompiler=/wd4244;-Xcompiler=/wd4267")
    set(_krita_cuda_exact_opts "-Xcompiler=/bigobj;-Xcompiler=/EHsc;-Xcompiler=/utf-8;-Xcompiler=/wd4244;-Xcompiler=/wd4267")
else()
    set(_krita_cuda_compile_opts "--use_fast_math;-Xcompiler=-fPIC")
    set(_krita_cuda_exact_opts "-Xcompiler=-fPIC")
endif()

set_source_files_properties(KisCudaKernels.cu KisGpuBlendKernels.cu KisGpuImageOpsKernels.cu KisGpuGmicKernels.cu PROPERTIES
    CUDA_SEPARABLE_COMPILATION OFF
    COMPILE_OPTIONS "${_krita_cuda_compile_opts}"
)
set_source_files_properties(KisGpuGmicPrimitivesKernels.cu PROPERTIES
    CUDA_SEPARABLE_COMPILATION OFF
    COMPILE_OPTIONS "${_krita_cuda_exact_opts}"
)

set_target_properties(kritagpu_kernels PROPERTIES
    CUDA_STANDARD 17
    CUDA_STANDARD_REQUIRED ON
    CUDA_ARCHITECTURES "${CMAKE_CUDA_ARCHITECTURES}"
    CUDA_RUNTIME_LIBRARY Shared
    POSITION_INDEPENDENT_CODE ON
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
)

if (WIN32)
    target_compile_definitions(kritagpu_kernels PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _USE_MATH_DEFINES)
endif()

target_include_directories(kritagpu_kernels
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(kritagpu_kernels
    PUBLIC
        CUDA::cudart
)

set(kritagpu_LIB_SRCS
    KisCudaContext.cpp
    KisGpuTileCache.cpp
    KisGpuCanvasPresenter.cpp
    KisGpuProfiler.cpp
    KisGpuImageOps.cpp
    KisGpuGmicOps.cpp
    KisGpuGmicPrimitives.cpp
    KisGpuGmicShim.cpp
    KisGpuStrokeSession.cpp
)

kis_add_library(kritagpu SHARED ${kritagpu_LIB_SRCS})

set_target_properties(kritagpu PROPERTIES
    CUDA_RUNTIME_LIBRARY Shared
    VERSION ${GENERIC_KRITA_LIB_VERSION}
    SOVERSION ${GENERIC_KRITA_LIB_SOVERSION}
)

if (WIN32)
    target_compile_definitions(kritagpu PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _USE_MATH_DEFINES)
endif()

target_include_directories(kritagpu
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>
)

target_link_libraries(kritagpu
    PUBLIC
        kritaimage
        kritalibbrush
        kritapigment
        kritaglobal
        Qt${QT_MAJOR_VERSION}::Core
        Qt${QT_MAJOR_VERSION}::Concurrent
        Qt${QT_MAJOR_VERSION}::Gui
        Qt${QT_MAJOR_VERSION}::OpenGL
        CUDA::cudart
    PRIVATE
        kritagpu_kernels
        OpenGL::GL
        $<$<PLATFORM_ID:Linux>:dl>
)

generate_export_header(kritagpu BASE_NAME kritagpu)
install(TARGETS kritagpu ${INSTALL_TARGETS_DEFAULT_ARGS})

add_subdirectory(tests)
