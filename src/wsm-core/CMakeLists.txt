if(WIN32)
    add_library(wsm-core STATIC
        src/host_probe.cpp
        src/vm_manager.cpp
        src/qmp_unix.cpp
    )
    target_link_libraries(wsm-core PUBLIC
        wsm-proto
        WinHvPlatform
        dxgi
        ws2_32
    )
else()
    add_library(wsm-core STATIC
        src/host_probe_linux.cpp
        src/vm_manager_linux.cpp
        src/qmp_unix_linux.cpp
        src/posix_process_linux.cpp
    )
    target_link_libraries(wsm-core PUBLIC
        wsm-proto
        Threads::Threads
        ${CMAKE_DL_LIBS}
    )
endif()

target_include_directories(wsm-core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
