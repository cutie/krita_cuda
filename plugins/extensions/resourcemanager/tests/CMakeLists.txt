include_directories(${CMAKE_CURRENT_SOURCE_DIR}/..)

kis_add_tests(
    TestSutImporter.cpp
    LINK_LIBRARIES kritasutimporter kritalibpaintop kritalibbrush kritaimage kritaresources kritaui kritatestsdk Qt${QT_MAJOR_VERSION}::Sql
)
