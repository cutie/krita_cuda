include(KritaAddBrokenUnitTest)

kis_add_test(
    KisGpuTileCacheTest.cpp
    TEST_NAME KisGpuTileCacheTest
    LINK_LIBRARIES kritagpu kritaimage kritapigment Qt${QT_MAJOR_VERSION}::Test Qt${QT_MAJOR_VERSION}::OpenGL OpenGL::GL CUDA::cudart
)

kis_add_test(
    KisGpuImageOpsTest.cpp
    TEST_NAME KisGpuImageOpsTest
    LINK_LIBRARIES kritagpu kritaimage kritapigment Qt${QT_MAJOR_VERSION}::Test CUDA::cudart kritatestsdk
)

kis_add_test(
    KisGpuBlendOpsTest.cpp
    TEST_NAME KisGpuBlendOpsTest
    LINK_LIBRARIES kritagpu kritaimage kritapigment Qt${QT_MAJOR_VERSION}::Test CUDA::cudart
)

kis_add_test(
    KisGpuFloodSelectionTest.cpp KisAntiAliasSerialReference.cpp
    TEST_NAME KisGpuFloodSelectionTest
    LINK_LIBRARIES kritagpu kritaimage kritapigment Qt${QT_MAJOR_VERSION}::Test CUDA::cudart kritatestsdk
)

if (EXISTS "${CMAKE_SOURCE_DIR}/libs/gmic/src/CImg.h")
    kis_add_test(
        KisGpuGmicPrimitivesParityTest.cpp
        TEST_NAME KisGpuGmicPrimitivesParityTest
        LINK_LIBRARIES kritagpu Qt${QT_MAJOR_VERSION}::Test CUDA::cudart
    )
    target_include_directories(KisGpuGmicPrimitivesParityTest PRIVATE "${CMAKE_SOURCE_DIR}/libs/gmic/src")
endif()
