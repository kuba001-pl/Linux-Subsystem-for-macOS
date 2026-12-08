if(WIN32)
    add_library(wsm-compositor STATIC
        src/compositor.cpp
        src/keycodes.cpp
    )
    target_link_libraries(wsm-compositor PUBLIC
        wsm-proto
        d3d11
        dxgi
        dcomp
        user32
    )
else()
    pkg_check_modules(GTK3 REQUIRED IMPORTED_TARGET GLOBAL gtk+-3.0)
    pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
    add_library(wsm-compositor STATIC
        src/compositor_linux.cpp
        src/keycodes.cpp
    )
    target_link_libraries(wsm-compositor PUBLIC wsm-proto Threads::Threads)
    target_link_libraries(wsm-compositor PRIVATE PkgConfig::GTK3 PkgConfig::X11)
endif()

target_include_directories(wsm-compositor PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
