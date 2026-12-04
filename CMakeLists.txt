cmake_minimum_required(VERSION 3.24)

project(CyNodyr VERSION 0.2.3 LANGUAGES CXX
        DESCRIPTION "Game networking engine on CyTransport: client-server, P2P/host migration, server meshing, async database")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(CYNODYR_BUILD_TESTS "Build the regression tests" OFF)
option(CYNODYR_BUILD_EXAMPLES "Build the examples" OFF)
option(CYNODYR_BUILD_MEASUREMENTS "Build the measurement (benchmark) executable" OFF)
option(CYNODYR_SANITIZE_ADDRESS "Build with AddressSanitizer" OFF)
option(CYNODYR_WARNINGS_AS_ERRORS "Treat warnings as errors" OFF)
option(CYNODYR_ENABLE_CYKIVE "Build CyNodyr::CyKiveCodec (INetSerializer on CyKive)" OFF)
option(CYNODYR_ENABLE_DB_SQL "Build CyNodyr::DbSql (IDatabaseBackend on SQLite/PostgreSQL/Redis)" OFF)
option(CYNODYR_TRACE "Instrument CyNodyr with the application's common CyInsightLib runtime" OFF)
option(CYNODYR_INSTALL "Install the libraries, CMake package and documentation" ${PROJECT_IS_TOP_LEVEL})

include(cmake/CyNodyrTrace.cmake)

# --- CyTransport: the only base dependency. Never downloaded: it must already be installed. ----------
# Sibling checkouts are tried as a convenience; CMAKE_PREFIX_PATH or CyTransport_DIR always win.
find_package(CyTransport CONFIG QUIET)
if(NOT CyTransport_FOUND)
    find_package(CyTransport CONFIG REQUIRED
        HINTS "$ENV{CYTRANSPORT_PREFIX}"
              "${CMAKE_CURRENT_SOURCE_DIR}/../CyTransport/build/install"
              "${CMAKE_CURRENT_SOURCE_DIR}/../../CyTransport/build/install")
endif()
find_package(Threads REQUIRED)

# --- CySkalyr (maths, deterministic) and CySokl (found by CySkalyr's own package) ------------------
# Same lookup as CyTransport. CySkalyr's package finds CySokl through find_dependency: the CySokl
# prefix must be reachable too (CMAKE_PREFIX_PATH, CYSOKL_PREFIX or a sibling checkout).
find_package(CySkalyr 0.7 CONFIG QUIET)
if(NOT CySkalyr_FOUND)
    find_package(CySokl 0.2 CONFIG REQUIRED
        HINTS "$ENV{CYSOKL_PREFIX}"
              "${CMAKE_CURRENT_SOURCE_DIR}/../CySokl/build/install"
              "${CMAKE_CURRENT_SOURCE_DIR}/../../CySokl/build/install")
    find_package(CySkalyr 0.7 CONFIG REQUIRED
        HINTS "$ENV{CYSKALYR_PREFIX}"
              "${CMAKE_CURRENT_SOURCE_DIR}/../CySkalyr/build/install"
              "${CMAKE_CURRENT_SOURCE_DIR}/../../CySkalyr/build/install")
endif()

# A CyTransport install usually ships one configuration (Release).
if(NOT DEFINED CMAKE_MAP_IMPORTED_CONFIG_RELWITHDEBINFO)
    set(CMAKE_MAP_IMPORTED_CONFIG_RELWITHDEBINFO "RelWithDebInfo;Release")
endif()
if(NOT DEFINED CMAKE_MAP_IMPORTED_CONFIG_MINSIZEREL)
    set(CMAKE_MAP_IMPORTED_CONFIG_MINSIZEREL "MinSizeRel;Release")
endif()

function(cynodyr_set_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /MP)
        if(CYNODYR_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        if(CYNODYR_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
    if(CYNODYR_SANITIZE_ADDRESS)
        if(MSVC)
            target_compile_options(${target} PRIVATE /fsanitize=address)
        else()
            target_compile_options(${target} PRIVATE -fsanitize=address -fno-omit-frame-pointer)
            target_link_options(${target} PRIVATE -fsanitize=address)
        endif()
    endif()
endfunction()

# --- CyNodyr::Core ---------------------------------------------------------------------------------
set(CYNODYR_CORE_SOURCES
    src/core/NetSerializer.cpp
    src/core/RateLimiter.cpp
    src/core/ClockSync.cpp
    src/core/Version.cpp
    src/transport/BandwidthBudget.cpp
    src/transport/SessionBridge.cpp
    src/replication/NetEntity.cpp
    src/replication/InterestGraph.cpp
    src/replication/SnapshotCodec.cpp
    src/replication/RpcRouter.cpp
    src/realtime/PredictionBuffer.cpp
    src/realtime/InterpolationBuffer.cpp
    src/realtime/RewindHistory.cpp
    src/topology/ClientServer.cpp
    src/topology/PeerToPeer.cpp
    src/topology/HostSession.cpp
    src/meshing/ZoneDirectory.cpp
    src/meshing/GhostManager.cpp
    src/meshing/AuthorityHandoff.cpp
    src/meshing/DynamicSplitter.cpp
    src/meshing/ReplicationLayer.cpp
    src/meshing/SimNode.cpp
    src/database/DatabaseBackend.cpp
    src/database/InMemoryDb.cpp
    src/database/WalFileDb.cpp
    src/database/AsyncDbService.cpp
    src/database/DistributedLease.cpp
)
# Milestones land one after the other: only the sources that exist are compiled.
set(_cynodyr_sources "")
foreach(_src IN LISTS CYNODYR_CORE_SOURCES)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_src}")
        list(APPEND _cynodyr_sources "${_src}")
    endif()
endforeach()

add_library(CyNodyrCore STATIC ${_cynodyr_sources})
add_library(CyNodyr::Core ALIAS CyNodyrCore)
set_target_properties(CyNodyrCore PROPERTIES EXPORT_NAME Core OUTPUT_NAME CyNodyrCore)
target_include_directories(CyNodyrCore PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_include_directories(CyNodyrCore PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(CyNodyrCore PUBLIC cxx_std_20)
# CySkalyr is PUBLIC: its types are part of CyNodyr's API, and its -ffp-contract=off must reach every
# translation unit that computes what another machine reproduces.
target_link_libraries(CyNodyrCore PUBLIC CyTransport::CyTransport CySkalyr::CySkalyr PRIVATE Threads::Threads)
cynodyr_set_warnings(CyNodyrCore)
cynodyr_configure_trace(CyNodyrCore)

add_library(CyNodyr INTERFACE)
add_library(CyNodyr::CyNodyr ALIAS CyNodyr)
target_link_libraries(CyNodyr INTERFACE CyNodyrCore)

# --- Opt-in bridges (OFF by default; interfaces are ready in Core) ------------------------------------
if(CYNODYR_ENABLE_CYKIVE)
    find_package(CyKive CONFIG REQUIRED)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/bridges/CyKiveCodec.cpp")
        message(FATAL_ERROR "CYNODYR_ENABLE_CYKIVE=ON: src/bridges/CyKiveCodec.cpp is not part of this release yet. "
                            "Implement cynodyr::INetSerializer on CyKive there (see docs/ConsumerHandoff.md).")
    endif()
    add_library(CyNodyrCyKiveCodec STATIC src/bridges/CyKiveCodec.cpp)
    add_library(CyNodyr::CyKiveCodec ALIAS CyNodyrCyKiveCodec)
    set_target_properties(CyNodyrCyKiveCodec PROPERTIES EXPORT_NAME CyKiveCodec)
    target_link_libraries(CyNodyrCyKiveCodec PUBLIC CyNodyrCore CyKive::CyKive)
    cynodyr_set_warnings(CyNodyrCyKiveCodec)
endif()
if(CYNODYR_ENABLE_DB_SQL)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/bridges/DbSql.cpp")
        message(FATAL_ERROR "CYNODYR_ENABLE_DB_SQL=ON: src/bridges/DbSql.cpp is not part of this release yet. "
                            "Implement cynodyr::IDatabaseBackend there (see docs/ServerDatabasePersistence.md).")
    endif()
    add_library(CyNodyrDbSql STATIC src/bridges/DbSql.cpp)
    add_library(CyNodyr::DbSql ALIAS CyNodyrDbSql)
    set_target_properties(CyNodyrDbSql PROPERTIES EXPORT_NAME DbSql)
    target_link_libraries(CyNodyrDbSql PUBLIC CyNodyrCore)
    cynodyr_set_warnings(CyNodyrDbSql)
endif()

# --- Tests, measurements, examples ---------------------------------------------------------------------
function(cynodyr_add_executable name source)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${source}")
        add_executable(${name} ${source})
        target_link_libraries(${name} PRIVATE CyNodyr::CyNodyr CyTransport::Loopback CyTransport::Udp Threads::Threads)
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
        cynodyr_configure_trace(${name})
        cynodyr_set_warnings(${name})
        set(CYNODYR_LAST_TARGET_ADDED TRUE PARENT_SCOPE)
    else()
        set(CYNODYR_LAST_TARGET_ADDED FALSE PARENT_SCOPE)
    endif()
endfunction()

if(CYNODYR_BUILD_TESTS OR CYNODYR_BUILD_MEASUREMENTS OR CYNODYR_BUILD_EXAMPLES)
    if(NOT TARGET CyTransport::Loopback OR NOT TARGET CyTransport::Udp)
        message(FATAL_ERROR "Tests, measurements and examples need CyTransport::Loopback and CyTransport::Udp.")
    endif()
endif()

if(CYNODYR_BUILD_TESTS)
    enable_testing()
    foreach(_test Contracts ClientServerNetSimRegression PredictionRollbackRewindRegression
                  P2pHostMigrationRegression ServerMeshingRegression DatabasePersistenceRegression)
        cynodyr_add_executable(CyNodyr${_test} tests/${_test}.cpp)
        if(CYNODYR_LAST_TARGET_ADDED)
            add_test(NAME ${_test} COMMAND CyNodyr${_test})
            set_tests_properties(${_test} PROPERTIES TIMEOUT 300)
        endif()
    endforeach()
    if(CYNODYR_TRACE)
        cynodyr_add_executable(CyNodyrTraceIntegration tests/TraceIntegration.cpp)
        target_link_libraries(CyNodyrTraceIntegration PRIVATE CyInsightLib::Trace)
        add_test(NAME TraceIntegration COMMAND CyNodyrTraceIntegration)
        set_tests_properties(TraceIntegration PROPERTIES TIMEOUT 30)
    endif()
    # Compile this fixture without the trace runtime even when CyNodyr itself is instrumented.
    add_executable(CyNodyrTraceDisabled tests/TraceDisabled.cpp)
    target_compile_features(CyNodyrTraceDisabled PRIVATE cxx_std_20)
    target_compile_definitions(CyNodyrTraceDisabled PRIVATE CYNODYR_TRACE_ENABLED=0)
    target_include_directories(CyNodyrTraceDisabled PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
    cynodyr_set_warnings(CyNodyrTraceDisabled)
    add_test(NAME TraceDisabled COMMAND CyNodyrTraceDisabled)
endif()

if(CYNODYR_BUILD_MEASUREMENTS)
    cynodyr_add_executable(CyNodyrMeasurements tests/Measurements.cpp)
endif()

if(CYNODYR_BUILD_EXAMPLES)
    foreach(_example ClientServerPredictionDemo P2pHostMigrationDemo DynamicServerMeshingDemo
                     ServerDatabasePersistenceDemo)
        cynodyr_add_executable(CyNodyr${_example} examples/${_example}.cpp)
    endforeach()
endif()

# --- Install & package -----------------------------------------------------------------------------
if(CYNODYR_INSTALL)
    set(_cynodyr_install_targets CyNodyrCore CyNodyr)
    if(TARGET CyNodyrCyKiveCodec)
        list(APPEND _cynodyr_install_targets CyNodyrCyKiveCodec)
    endif()
    if(TARGET CyNodyrDbSql)
        list(APPEND _cynodyr_install_targets CyNodyrDbSql)
    endif()

    install(TARGETS ${_cynodyr_install_targets} EXPORT CyNodyrTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(DIRECTORY include/cynodyr DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(EXPORT CyNodyrTargets NAMESPACE CyNodyr:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/CyNodyr)

    configure_package_config_file(cmake/CyNodyrConfig.cmake.in
        "${CMAKE_CURRENT_BINARY_DIR}/CyNodyrConfig.cmake"
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/CyNodyr)
    write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/CyNodyrConfigVersion.cmake"
        VERSION ${PROJECT_VERSION} COMPATIBILITY SameMinorVersion)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/CyNodyrConfig.cmake"
                  "${CMAKE_CURRENT_BINARY_DIR}/CyNodyrConfigVersion.cmake"
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/CyNodyr)

    # Ship the complete offline reader, without the documentation authoring workspace.
    install(DIRECTORY Documentation DESTINATION ${CMAKE_INSTALL_DOCDIR}
            PATTERN ".gitkeep" EXCLUDE)
    install(FILES LICENSE THIRD_PARTY_NOTICES.md DESTINATION ${CMAKE_INSTALL_DOCDIR})
endif()
