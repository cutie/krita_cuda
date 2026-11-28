set(CMAKE_CUDA_ARCHITECTURES 86)
set(CMAKE_CUDA_COMPILER "/opt/cuda/bin/nvcc")
enable_language(CUDA)
find_package(CUDAToolkit REQUIRED)
find_package(OpenGL REQUIRED)

set(kritagpu_LIB_SRCS
    KisCudaKernels.cu
    KisGpuBlendKernels.cu
    KisGpuImageOpsKernels.cu
    KisCudaContext.cpp
    KisGpuTileCache.cpp
    KisGpuCanvasPresenter.cpp
    KisGpuProfiler.cpp
    KisGpuImageOps.cpp
    KisGpuStrokeSession.cpp
)

kis_add_library(kritagpu SHARED ${kritagpu_LIB_SRCS})

set_source_files_properties(KisCudaKernels.cu KisGpuBlendKernels.cu KisGpuImageOpsKernels.cu PROPERTIES
    CUDA_SEPARABLE_COMPILATION OFF
    COMPILE_OPTIONS "--use_fast_math;-Xcompiler=-fPIC"
)

set_target_properties(kritagpu PROPERTIES
    CUDA_STANDARD 17
    CUDA_STANDARD_REQUIRED ON
    CUDA_ARCHITECTURES 86
    VERSION ${GENERIC_KRITA_LIB_VERSION}
    SOVERSION ${GENERIC_KRITA_LIB_SOVERSION}
)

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
        OpenGL::GL
)

generate_export_header(kritagpu BASE_NAME kritagpu)
install(TARGETS kritagpu ${INSTALL_TARGETS_DEFAULT_ARGS})

add_subdirectory(tests)
