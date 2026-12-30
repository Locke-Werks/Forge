configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/stub.rc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/stub.rc"
    @ONLY
)

# Everything that is not the entry point or the window, so a test can link it.
add_library(lwstub_ops STATIC
    ops.cpp
    checks.cpp
    actions.cpp
    folders.cpp
    hooks.cpp
    journal.cpp
    services.cpp
    undo.cpp
    usercontext.cpp
)

target_include_directories(lwstub_ops PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

target_link_libraries(lwstub_ops PUBLIC
    lwi_core
    shell32
    ole32
    oleaut32
    propsys      # PKEY_AppUserModel_ID and InitPropVariantFromString
    shlwapi
    advapi32
    rstrtmgr    # Restart Manager, for finding what holds a file open
    userenv     # CreateEnvironmentBlock, for running a hook as the real user
    wtsapi32    # WTSQueryUserToken, for the same thing under a deployment tool
)

lwi_apply_warnings(lwstub_ops)
lwi_apply_hardening(lwstub_ops)

add_executable(lwstub WIN32
    main.cpp
    ui.cpp
    theme.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/stub.rc"
)

# All in-box. The stub links nothing from vcpkg and carries no third-party code,
# which is the property that keeps its parse surface to the container alone.
target_link_libraries(lwstub PRIVATE
    lwstub_ops
    d2d1
    dwrite
    dwmapi
    windowscodecs
    comctl32
)

lwi_apply_warnings(lwstub)
lwi_apply_hardening(lwstub)
lwi_embed_manifest(lwstub "${CMAKE_CURRENT_SOURCE_DIR}/resources/stub.manifest")
