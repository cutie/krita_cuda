include_directories(${CMAKE_CURRENT_SOURCE_DIR}/..)
kis_add_test(KisCelWarpTest.cpp ../KisCelWarpSession.cpp ../KisCelTrace.cpp ../KisCelLines.cpp
    TEST_NAME plugins-paintops-celwarp-KisCelWarpTest
    LINK_LIBRARIES kritaimage kritatestsdk ${CELWARP_POTRACE})
if (CELWARP_POTRACE)
    target_compile_definitions(plugins-paintops-celwarp-KisCelWarpTest PRIVATE HAVE_POTRACE)
endif()
