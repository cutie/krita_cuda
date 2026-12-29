kis_add_library(kritagmiccuda MODULE GmicCudaPlugin.cpp)
target_link_libraries(kritagmiccuda kritaui kritaimage kritagpu)
install(TARGETS kritagmiccuda DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})
install(FILES gmiccuda.action DESTINATION ${KDE_INSTALL_DATADIR}/krita/actions)
