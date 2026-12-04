# Only CyNodyr targets opt in. Never change dependency compiler flags or instrumentation modes.
if(CYNODYR_TRACE AND NOT TARGET CyInsightLib::CyInsightLib)
    find_package(CyInsightLib 0.1.1 CONFIG QUIET HINTS "$ENV{CYINSIGHTLIB_PREFIX}")
    if(NOT TARGET CyInsightLib::CyInsightLib)
        include(FetchContent)
        FetchContent_Declare(CyInsightLib
            GIT_REPOSITORY https://github.com/MrMybal/CyInsightLib.git
            GIT_TAG bc844721f2c1be0d037cc506be4f7d0d921329a4 # v0.1.1
            GIT_SUBMODULES "")
        function(cynodyr_provide_trace_runtime)
            set(BUILD_SHARED_LIBS ON)
            set(CYINSIGHTLIB_ENABLED ON)
            set(CYINSIGHTLIB_BUILD_TESTS OFF)
            set(CYINSIGHTLIB_BUILD_EXAMPLE OFF)
            set(CYINSIGHTLIB_BUILD_BENCHMARK OFF)
            # A standalone traced package exports this dependency too. A parent application
            # normally disables CyNodyr installation and supplies the runtime itself.
            set(CYINSIGHTLIB_INSTALL ${CYNODYR_INSTALL})
            FetchContent_MakeAvailable(CyInsightLib)
        endfunction()
        cynodyr_provide_trace_runtime()
    endif()
endif()

function(cynodyr_configure_trace target)
    target_compile_definitions(${target} PRIVATE CYNODYR_TRACE_ENABLED=$<BOOL:${CYNODYR_TRACE}>)
    if(CYNODYR_TRACE)
        target_link_libraries(${target} PRIVATE CyInsightLib::CyInsightLib)
        get_target_property(_kind ${target} TYPE)
        get_target_property(_runtime_kind CyInsightLib::CyInsightLib TYPE)
        if(WIN32 AND _kind STREQUAL "EXECUTABLE" AND _runtime_kind STREQUAL "SHARED_LIBRARY")
            add_custom_command(TARGET ${target} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:CyInsightLib::CyInsightLib> $<TARGET_FILE_DIR:${target}>
                VERBATIM)
        endif()
    endif()
endfunction()
