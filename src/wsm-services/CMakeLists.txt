if(WIN32)
    add_library(wsm-services STATIC
        src/services.cpp
    )
    target_link_libraries(wsm-services PUBLIC
        wsm-proto
        ole32
        user32
    )
else()
    add_library(wsm-services STATIC
        src/services_linux.cpp
    )
    target_link_libraries(wsm-services PUBLIC
        wsm-proto
        wsm-core
        Threads::Threads
    )
endif()

target_include_directories(wsm-services PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
