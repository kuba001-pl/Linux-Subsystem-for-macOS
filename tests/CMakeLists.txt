add_executable(wsm_qmp_input_tests wsm_qmp_input_tests.cpp)
target_link_libraries(wsm_qmp_input_tests PRIVATE wsm-core)
add_test(NAME wsm_qmp_input_tests COMMAND wsm_qmp_input_tests)

add_executable(wsm_qmp_inheritance_tests wsm_qmp_inheritance_tests.cpp)
target_link_libraries(wsm_qmp_inheritance_tests PRIVATE wsm-core)
add_test(NAME wsm_qmp_inheritance_tests COMMAND wsm_qmp_inheritance_tests)

if(UNIX AND NOT APPLE)
    add_executable(wsm_linux_core_tests wsm_linux_core_tests.cpp)
    target_link_libraries(wsm_linux_core_tests PRIVATE wsm-core wsm-services)
    add_test(NAME wsm_linux_core_tests COMMAND wsm_linux_core_tests)
endif()

if(LSM_BUILD_COMPOSITOR)
    if(WIN32)
        add_executable(wsm_fullscreen_tests wsm_fullscreen_tests.cpp)
        target_link_libraries(wsm_fullscreen_tests PRIVATE wsm-compositor)
        add_test(NAME wsm_fullscreen_tests COMMAND wsm_fullscreen_tests)
    else()
        # Opens real windows on the desktop; reports SKIP (77) without a display.
        add_executable(wsm_compositor_linux_tests wsm_compositor_linux_tests.cpp)
        target_link_libraries(wsm_compositor_linux_tests PRIVATE wsm-compositor PkgConfig::GTK3)
        add_test(NAME wsm_compositor_linux_tests COMMAND wsm_compositor_linux_tests)
        set_tests_properties(wsm_compositor_linux_tests PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    endif()
endif()

if(LSM_BUILD_RUNTIME)
    add_executable(wsm_core_tests wsm_core_tests.cpp)
    target_link_libraries(wsm_core_tests PRIVATE
        wsm-core
        wsm-compositor
        wsm-services
        wsm-appman
    )
    add_test(NAME wsm_core_tests COMMAND wsm_core_tests)

    add_executable(wsm_app_sync_tests wsm_app_sync_tests.cpp ../src/wsm-runtime/src/runtime_password.cpp)
    target_link_libraries(wsm_app_sync_tests PRIVATE wsm-appman)
    target_compile_definitions(wsm_app_sync_tests PRIVATE WSM_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/setup_assistant")
    add_test(NAME wsm_app_sync_tests COMMAND wsm_app_sync_tests)

    add_executable(wsm_child_process_tests wsm_child_process_tests.cpp)
    target_link_libraries(wsm_child_process_tests PRIVATE wsm-appman)
    add_test(NAME wsm_child_process_tests COMMAND wsm_child_process_tests)

    add_executable(wsm_runtime_storage_tests wsm_runtime_storage_tests.cpp)
    target_link_libraries(wsm_runtime_storage_tests PRIVATE wsm-appman)
    add_test(NAME wsm_runtime_storage_tests COMMAND wsm_runtime_storage_tests)

    if(WIN32)
        find_program(WSM_TEST_BASH NAMES bash PATHS "${PROJECT_SOURCE_DIR}/toolchains/msys64/usr/bin" NO_DEFAULT_PATH)
    else()
        find_program(WSM_TEST_BASH NAMES bash)
    endif()
    if(WSM_TEST_BASH)
        add_executable(wsm_recovery_script_tests wsm_recovery_script_tests.cpp)
        target_link_libraries(wsm_recovery_script_tests PRIVATE wsm-appman)
        add_test(NAME wsm_recovery_script_tests COMMAND wsm_recovery_script_tests "${WSM_TEST_BASH}")
        add_test(NAME wsm_stage_installer_tests COMMAND "${WSM_TEST_BASH}"
            "${CMAKE_CURRENT_SOURCE_DIR}/wsm-stage-installer-tests.sh"
            "${PROJECT_SOURCE_DIR}/src/wsm-guest/provision/wsm-stage-installer.sh")
    endif()
endif()
