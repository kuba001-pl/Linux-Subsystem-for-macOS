if(WIN32)
add_library(wsm-appman STATIC
    src/app_registry.cpp
    src/guest_bridge.cpp
    src/shell_integration.cpp
    src/provisioner.cpp
    src/runtime_host.cpp
    src/window_streamer.cpp
    src/setup_assistant.cpp
    src/runtime_storage.cpp
    src/app_installer.cpp
    src/webdav_server.cpp
    src/updater.cpp
)
target_include_directories(wsm-appman PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(wsm-appman PUBLIC
    wsm-core
    wsm-compositor
    wsm-services
    ws2_32
    ole32
    shell32
    advapi32
    psapi
    winhttp
    bcrypt
)

add_executable(wsm src/wsm_cli.cpp)
target_link_libraries(wsm PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
)

add_executable(wsmd src/wsmd.cpp)
target_link_libraries(wsmd PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
    ws2_32
)

add_executable(WsmManager WIN32 src/wsm_manager_launcher.cpp src/runtime_password.cpp)
target_include_directories(WsmManager PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
set(WSM_WEBVIEW2_DIR "${PROJECT_SOURCE_DIR}/third_party/webview2" CACHE PATH "Extracted Microsoft.Web.WebView2 SDK")
target_include_directories(WsmManager PRIVATE
    "${WSM_WEBVIEW2_DIR}/build/native/include"
)
target_link_libraries(WsmManager PRIVATE
    wsm-core
    "${WSM_WEBVIEW2_DIR}/build/native/x64/WebView2LoaderStatic.lib"
    dwmapi
    ole32
    ws2_32
    shell32
    advapi32
)

# Target of every Mac app's Start menu / Desktop shortcut (GUI subsystem: no console flash).
add_executable(wsmlaunch WIN32 src/wsm_app_launcher.cpp)
target_link_libraries(wsmlaunch PRIVATE ws2_32 shell32)

# App icon: compiled with rc.exe directly (the Ninja RC rule passes "-I dir", which this rc rejects).
set(WSM_RES "${CMAKE_CURRENT_BINARY_DIR}/wsm.res")
add_custom_command(OUTPUT "${WSM_RES}"
    COMMAND "${CMAKE_RC_COMPILER}" /nologo /fo "${WSM_RES}" "${CMAKE_CURRENT_SOURCE_DIR}/wsm.rc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/wsm.rc" "${CMAKE_SOURCE_DIR}/assets/brand/wsm.ico"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
add_custom_target(wsm_icon_res DEPENDS "${WSM_RES}")
foreach(t wsm wsmd WsmManager wsmlaunch)
    add_dependencies(${t} wsm_icon_res)
    target_link_options(${t} PRIVATE "${WSM_RES}")
endforeach()

else()
    # Linux: the same runtime library and programs, named lsm (CLI), lsmd (daemon) and lsmlaunch
    # (target of each Mac app's .desktop entry). LsmManager (GTK3 + WebKitGTK) comes with the UI.
    pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
    pkg_check_modules(APPINDICATOR IMPORTED_TARGET ayatana-appindicator3-0.1)

    add_library(wsm-appman STATIC
        src/app_registry.cpp
        src/guest_bridge.cpp
        src/shell_integration.cpp
        src/provisioner.cpp
        src/runtime_host.cpp
        src/window_streamer.cpp
        src/setup_assistant.cpp
        src/runtime_storage.cpp
        src/app_installer.cpp
        src/webdav_server.cpp
        src/updater.cpp
    )
    target_include_directories(wsm-appman PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(wsm-appman PUBLIC
        wsm-core
        wsm-compositor
        wsm-services
        Threads::Threads
        PkgConfig::CURL
        OpenSSL::Crypto
    )

    add_executable(lsm src/wsm_cli.cpp)
    target_link_libraries(lsm PRIVATE wsm-core wsm-compositor wsm-services wsm-appman)

    add_executable(lsmd src/wsmd.cpp)
    target_link_libraries(lsmd PRIVATE wsm-core wsm-compositor wsm-services wsm-appman PkgConfig::GTK3)
    if(APPINDICATOR_FOUND)
        target_link_libraries(lsmd PRIVATE PkgConfig::APPINDICATOR)
        target_compile_definitions(lsmd PRIVATE WSM_HAVE_APPINDICATOR=1)
    endif()

    add_executable(lsmlaunch src/wsm_app_launcher.cpp)
    target_link_libraries(lsmlaunch PRIVATE wsm-core)

    pkg_check_modules(WEBKIT REQUIRED IMPORTED_TARGET webkit2gtk-4.1)
    add_executable(LsmManager src/wsm_manager_launcher_linux.cpp src/runtime_password.cpp)
    target_include_directories(LsmManager PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(LsmManager PRIVATE wsm-core PkgConfig::GTK3 PkgConfig::WEBKIT)
endif()
