kis_add_library(kritasyncbridge MODULE SyncBridgePlugin.cpp)
target_link_libraries(kritasyncbridge kritaui kritaimage WebP::webp WebP::libwebpmux)
install(TARGETS kritasyncbridge DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})
