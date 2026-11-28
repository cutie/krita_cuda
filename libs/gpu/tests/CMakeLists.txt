include(KritaAddBrokenUnitTest)

kis_add_test(
    KisGpuTileCacheTest.cpp
    TEST_NAME KisGpuTileCacheTest
    LINK_LIBRARIES kritagpu kritaimage kritapigment Qt${QT_MAJOR_VERSION}::Test Qt${QT_MAJOR_VERSION}::OpenGL OpenGL::GL CUDA::cudart
)
