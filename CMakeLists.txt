cmake_minimum_required(VERSION 3.20)
# A Conan build passes the version on the command line. Standalone builds can do the same.
set(APSIOD_CORE_VERSION "0.1.0")
if(APSIOD_VERSION)
  string(REGEX MATCH "^[0-9]+[.][0-9]+[.][0-9]+" APSIOD_CORE_VERSION "${APSIOD_VERSION}")
endif()
# What the programs say, such as 1.0.0-rc1: whoever reports a fault has to know which one it was
string(REGEX REPLACE "^[0-9]+[.][0-9]+[.][0-9]+-?" "" APSIOD_PRE_RELEASE "${APSIOD_VERSION}")
set(APSIOD_FULL_VERSION "${APSIOD_CORE_VERSION}")
if(APSIOD_PRE_RELEASE)
  string(APPEND APSIOD_FULL_VERSION "-${APSIOD_PRE_RELEASE}")
endif()
project(apsiod VERSION "${APSIOD_CORE_VERSION}"
  DESCRIPTION "Serves files over 9P, encrypted by TLS"
  LANGUAGES CXX
)

# kasofs::HostFS needs it
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "apsiod runs on Linux only")
endif()

option(COVERAGE "Generate coverage data" OFF)
option(SANITIZE "Enable 'sanitize' compiler flag" OFF)
option(PROFILE "Enable profile information" OFF)
option(APSIOD_BUILD_TESTS "Build unit tests (requires GTest)" ON)
option(APSIOD_BUILD_CLIENT "Build mount.9pfuse and mount.9ps (requires libfuse 3.17 and 9p-serial)" OFF)
set(APSIOD_CLIENT_SANITIZE "" CACHE STRING "Sanitizers for mount.9pfuse, as for -fsanitize, to test it")
option(APSIOD_CLIENT_SYSTEM_FUSE "Use the libfuse of the system for mount.9pfuse" OFF)
set(APSIOD_MOUNT_HELPER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/deps/9p-serial" CACHE PATH "Sources of 9p-serial")

include(cmake/compile_flags.cmake)
include(GNUInstallDirs)

find_package(libapsio CONFIG REQUIRED)
find_package(libclime CONFIG REQUIRED)
find_package(libkvic CONFIG REQUIRED)
find_package(liblogq CONFIG REQUIRED)
find_package(libmetriq CONFIG REQUIRED)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

# It listens to a network: make mistakes harder to exploit
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
include(CheckPIESupported)
check_pie_supported()

add_subdirectory(src)
if(APSIOD_BUILD_CLIENT)
  add_subdirectory(client)
endif()

if(APSIOD_BUILD_TESTS)
  enable_testing()
  add_subdirectory(test)
endif()

# ---------------------------------
# Installation
# ---------------------------------
set(APSIOD_UNIT_DIR "lib/systemd/system" CACHE STRING "Directory for the systemd unit. Empty: do not install it")

set(APSIOD_SYSUSERS_DIR "lib/sysusers.d" CACHE STRING "Directory for the account of the gateway. Empty: do not install it")

set(APSIOD_SERVICES apsiod@.service apsiod-gateway.service apsiod-user@.service)
foreach(service IN LISTS APSIOD_SERVICES)
  configure_file("systemd/${service}.in" "${service}" @ONLY)
endforeach()
install(FILES man/apsiod.8 DESTINATION ${CMAKE_INSTALL_MANDIR}/man8 COMPONENT daemon)
install(FILES man/apsiod.conf.5 DESTINATION ${CMAKE_INSTALL_MANDIR}/man5 COMPONENT daemon)
install(FILES docs/setup.md DESTINATION ${CMAKE_INSTALL_DOCDIR} COMPONENT daemon)
# Not with the documents, which minimal systems leave out, such as Ubuntu's
install(FILES docs/example.conf docs/gateway.conf docs/users.conf
  DESTINATION ${CMAKE_INSTALL_DATADIR}/apsiod/examples COMPONENT daemon)
if(APSIOD_UNIT_DIR)
  foreach(service IN LISTS APSIOD_SERVICES)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/${service}" DESTINATION ${APSIOD_UNIT_DIR} COMPONENT daemon)
  endforeach()
  install(FILES systemd/apsiod-user@.socket DESTINATION ${APSIOD_UNIT_DIR} COMPONENT daemon)
endif()
if(APSIOD_SYSUSERS_DIR)
  install(FILES systemd/apsiod.sysusers DESTINATION ${APSIOD_SYSUSERS_DIR} RENAME apsiod.conf COMPONENT daemon)
endif()

include(cmake/packages.cmake)

message(STATUS "BUILD_TYPE: ${CMAKE_BUILD_TYPE}")
message(STATUS "CXXFLAGS: ${CMAKE_CXX_FLAGS}")
message(STATUS "SANITIZE: ${SANITIZE}")
message(STATUS "COVERAGE: ${COVERAGE}")
