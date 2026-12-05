set(kritagpupreview_SOURCES
    GpuPreviewGLWidget.cpp
    GpuPreviewDock.cpp
    GpuPreviewPlugin.cpp
)

kis_add_library(kritagpupreview MODULE ${kritagpupreview_SOURCES})
target_link_libraries(kritagpupreview kritaimage kritaui Qt6::OpenGL Qt6::OpenGLWidgets)
install(TARGETS kritagpupreview DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})
install(FILES gpupreview.action DESTINATION ${KDE_INSTALL_DATADIR}/krita/actions)
