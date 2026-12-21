set(kritasutimporter_SOURCES
    sut/KisSutParser.cpp
    sut/KisSutToKritaConverter.cpp
)

add_library(kritasutimporter STATIC ${kritasutimporter_SOURCES})
set_target_properties(kritasutimporter PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(kritasutimporter
    PUBLIC
        kritalibpaintop
        kritalibbrush
        kritaimage
        kritaresources
        kritapigment
        kritastore
        Qt${QT_MAJOR_VERSION}::Sql
        ZLIB::ZLIB
)

add_executable(krita_sut_to_bundle sut/sut_to_bundle_main.cpp)
target_link_libraries(krita_sut_to_bundle kritasutimporter kritaui Qt${QT_MAJOR_VERSION}::Widgets)

set(kritaresourcemanager_SOURCES
    resourcemanager.cpp
    dlg_create_bundle.cpp
    dlg_bundle_manager.cpp
    dlg_embed_tags.cpp
    DlgResourceManager.cpp
    wdgtagselection.cpp
    ResourceImporter.cpp
    DlgResourceTypeForFile.cpp
    wdg_side.cpp
    page_resource_chooser.cpp
    page_tag_chooser.cpp
    page_bundle_saver.cpp
    page_metadata_info.cpp
    wdg_resource_preview.cpp
    KisResourceItemViewer.cpp
    wdgtagpreview.cpp
    sut/KisSutImportHelper.cpp
)

ki18n_wrap_ui(kritaresourcemanager_SOURCES
    wdgdlgcreatebundle.ui 
    wdgdlgbundlemanager.ui
    wdgdlgembedtags.ui
    WdgDlgResourceManager.ui
    wdgside.ui
    pageresourcechooser.ui
    pagetagchooser.ui
    pagebundlesaver.ui
    pagemetadatainfo.ui
    wdgresourcepreview.ui
    wdgtagpreview.ui
)

if(ANDROID)
    list(APPEND kritaresourcemanager_SOURCES
        KisSupporterBundlesDialog.cpp
        KisSupporterBundlesFetcher.cpp
        KisSupporterBundleWidget.cpp
    )
    ki18n_wrap_ui(kritaresourcemanager_SOURCES
        KisSupporterBundlesDialog.ui
        KisSupporterBundleWidget.ui
    )
endif()

kis_add_library(kritaresourcemanager MODULE ${kritaresourcemanager_SOURCES})
target_link_libraries(kritaresourcemanager kritasutimporter kritawidgets kritaui kritalibpaintop kritaresources kritaresourcewidgets)
install(TARGETS kritaresourcemanager  DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})
install(FILES resourcemanager.xmlgui  DESTINATION ${KDE_INSTALL_DATADIR}/kritaplugins)

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
