set (krita_BUNDLE_FILES
     README
     Krita_4_Default_Resources.bundle
     Krita_Artists_SeExpr_examples.bundle
     RGBA_brushes.bundle
     Krita_3_Default_Resources.bundle
)

install( FILES
    ${krita_BUNDLE_FILES}
    DESTINATION  ${KDE_INSTALL_DATADIR}/krita/bundles)
