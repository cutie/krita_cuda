# GMic bindings exposure.
set(kritaqmicinterface_SOURCES
    kis_qmic_import_tools.cpp
    kis_qmic_interface.cpp
    kis_qmic_plugin_interface.cpp
    kis_qmic_simple_convertor.cpp
    kis_qmic_synchronize_layers_command.cpp
)


set(kritaqmicinterface_HEADERS
    kis_qmic_interface.h
    kis_qmic_plugin_interface.h
    ${CMAKE_CURRENT_BINARY_DIR}/kritaqmicinterface_export.h
)

kis_add_library(kritaqmicinterface SHARED ${kritaqmicinterface_SOURCES})
generate_export_header(kritaqmicinterface)
target_link_libraries(kritaqmicinterface kritaui kritaimage)
if (TARGET kritagpu)
    target_link_libraries(kritaqmicinterface kritagpu)
endif()

set_target_properties(kritaqmicinterface
    PROPERTIES
    PUBLIC_HEADER "${kritaqmicinterface_HEADERS}"
)

set_target_properties(kritaqmicinterface PROPERTIES
    VERSION ${GENERIC_KRITA_LIB_VERSION} SOVERSION ${GENERIC_KRITA_LIB_SOVERSION}
)

install(TARGETS kritaqmicinterface ${INSTALL_TARGETS_DEFAULT_ARGS}
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

set(kritaqmic_SOURCES 
    QMic.cpp
)

ki18n_wrap_ui (
    kritaqmic_SOURCES
)

kis_add_library(kritaqmic MODULE ${kritaqmic_SOURCES})
target_link_libraries(kritaqmic kritaqmicinterface)

install(TARGETS kritaqmic LIBRARY DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})

option(KRITA_BUILD_INTRINSIC_GMIC "Build intrinsic krita_gmic_qt from libs/gmic" ON)
if (KRITA_BUILD_INTRINSIC_GMIC AND EXISTS "${CMAKE_SOURCE_DIR}/libs/gmic/gmic-qt/CMakeLists.txt")
    set(GMIC_QT_HOST "krita-plugin" CACHE STRING "" FORCE)
    set(GMIC_PATH "${CMAKE_SOURCE_DIR}/libs/gmic/src" CACHE STRING "" FORCE)
    set(ENABLE_SYSTEM_GMIC OFF CACHE BOOL "" FORCE)
    set(ENABLE_DYNAMIC_LINKING OFF CACHE BOOL "" FORCE)
    set(BUILD_WITH_QT6 ON CACHE BOOL "" FORCE)
    add_subdirectory("${CMAKE_SOURCE_DIR}/libs/gmic/gmic-qt" "${CMAKE_CURRENT_BINARY_DIR}/gmic-qt")
endif()

add_subdirectory(tests)
