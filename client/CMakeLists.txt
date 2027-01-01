# The clients: mount.9pfuse, and mount.9ps for the 9P driver of the kernel. The latter, and the code for TLS that both
# use, come from https://github.com/abbyssoul/9p-serial: see ci/fetch-mount-helper.sh
enable_language(C)

set(MOUNT_HELPER_DIR "${APSIOD_MOUNT_HELPER_DIR}/mount-helper")
if(NOT EXISTS "${MOUNT_HELPER_DIR}/mount_9ps.c")
  message(FATAL_ERROR "There is no 9p-serial at '${APSIOD_MOUNT_HELPER_DIR}'. Run ci/fetch-mount-helper.sh, "
    "or set APSIOD_MOUNT_HELPER_DIR")
endif()
file(STRINGS "${MOUNT_HELPER_DIR}/Makefile" MOUNT_HELPER_VERSION REGEX "^VERSION ")
string(REGEX REPLACE "^VERSION *[?]= *" "" MOUNT_HELPER_VERSION "${MOUNT_HELPER_VERSION}")

find_package(OpenSSL REQUIRED)
if(APSIOD_CLIENT_SYSTEM_FUSE)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(FUSE3 REQUIRED IMPORTED_TARGET fuse3>=3.17)
  set(FUSE_LIBRARY PkgConfig::FUSE3)
else()
  find_package(libfuse CONFIG REQUIRED)
  set(FUSE_LIBRARY libfuse::libfuse)
endif()
find_package(Threads REQUIRED)

# They talk to the network, and one of them as root for a moment
set(HARDENING -fstack-protector-strong -U_FORTIFY_SOURCE $<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=2>)

add_library(mount_helper OBJECT
  ${MOUNT_HELPER_DIR}/error.c ${MOUNT_HELPER_DIR}/net.c ${MOUNT_HELPER_DIR}/options.c ${MOUNT_HELPER_DIR}/tls.c)
set_target_properties(mount_helper PROPERTIES C_STANDARD 11)
target_include_directories(mount_helper PUBLIC ${MOUNT_HELPER_DIR})
target_link_libraries(mount_helper PUBLIC OpenSSL::SSL OpenSSL::Crypto)
target_compile_options(mount_helper PRIVATE ${HARDENING})

add_executable(mount.9ps ${MOUNT_HELPER_DIR}/mount_9ps.c ${MOUNT_HELPER_DIR}/mount.c ${MOUNT_HELPER_DIR}/p9check.c
  ${MOUNT_HELPER_DIR}/relay.c)
set_target_properties(mount.9ps PROPERTIES C_STANDARD 11)
target_compile_definitions(mount.9ps PRIVATE MOUNT9P_VERSION="${MOUNT_HELPER_VERSION}")
target_compile_options(mount.9ps PRIVATE ${HARDENING})
target_link_libraries(mount.9ps PRIVATE mount_helper -Wl,-z,relro,-z,now)

add_executable(mount.9pfuse mount_9pfuse.cpp)
target_compile_definitions(mount.9pfuse PRIVATE APSIOD_VERSION="${APSIOD_FULL_VERSION}")
target_compile_options(mount.9pfuse PRIVATE ${HARDENING} -Wno-old-style-cast -Wno-float-equal)
target_link_libraries(mount.9pfuse PRIVATE mount_helper ${FUSE_LIBRARY} Threads::Threads -Wl,-z,relro,-z,now)
if(APSIOD_CLIENT_SANITIZE)
  target_compile_options(mount.9pfuse PRIVATE
    -fsanitize=${APSIOD_CLIENT_SANITIZE} -fno-sanitize-recover=undefined -g -O1 -U_FORTIFY_SOURCE)
  target_link_options(mount.9pfuse PRIVATE -fsanitize=${APSIOD_CLIENT_SANITIZE})
endif()

install(TARGETS mount.9ps mount.9pfuse RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR} COMPONENT client)
install(FILES ${MOUNT_HELPER_DIR}/mount.9ps.8 mount.9pfuse.8 DESTINATION ${CMAKE_INSTALL_MANDIR}/man8 COMPONENT client)
