kis_add_library(kritapeek MODULE PeekPlugin.cpp)
target_link_libraries(kritapeek kritaimage kritaui)
install(TARGETS kritapeek DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})
