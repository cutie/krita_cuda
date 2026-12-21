include_directories(${CMAKE_CURRENT_SOURCE_DIR}/..)
kis_add_test(
    TestBrushBrowser.cpp
    ../BrushBrowserStore.cpp
    ../PresetDiffDialog.cpp
    TEST_NAME plugins-dockers-brushbrowser-TestBrushBrowser
    LINK_LIBRARIES Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Xml Qt6::Test
)
