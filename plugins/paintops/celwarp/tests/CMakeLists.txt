include_directories(${CMAKE_CURRENT_SOURCE_DIR}/..)
kis_add_test(KisCelWarpTest.cpp ../KisCelWarpSession.cpp
    TEST_NAME plugins-paintops-celwarp-KisCelWarpTest
    LINK_LIBRARIES kritaimage kritatestsdk)
