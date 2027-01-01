# The .deb packages: "cpack -G DEB" in a build for the prefix /usr. packaging/build.sh does that, and makes the archive.
set(APSIOD_PACKAGE_VERSION "${PROJECT_VERSION}" CACHE STRING "Version of the packages, such as 1.0.0~rc1")

set(PACKAGING_DIR "${CMAKE_CURRENT_SOURCE_DIR}/packaging")
set(CPACK_COMPONENTS_ALL daemon)
# conanfile.py collects the licenses of the libraries that the programs contain. packaging/build.sh fails without them
set(LICENSES_DIR "${CMAKE_BINARY_DIR}/generators/licenses")
install(FILES packaging/debian/daemon/copyright DESTINATION ${CMAKE_INSTALL_DOCDIR} COMPONENT daemon)
install(FILES "${LICENSES_DIR}/daemon/THIRD-PARTY-LICENSES" DESTINATION ${CMAKE_INSTALL_DOCDIR} COMPONENT daemon OPTIONAL)
if(APSIOD_BUILD_CLIENT)
  list(APPEND CPACK_COMPONENTS_ALL client)
  install(FILES packaging/debian/client/copyright DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/doc/apsiod-client
    COMPONENT client)
  install(FILES "${LICENSES_DIR}/client/THIRD-PARTY-LICENSES" DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/doc/apsiod-client
    COMPONENT client OPTIONAL)
endif()

set(CPACK_GENERATOR DEB)
set(CPACK_PACKAGE_VENDOR "Ivan Ryabov")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "")  # Or it is put before the descriptions of both
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/abbyssoul/apsiod")
set(CPACK_PACKAGING_INSTALL_PREFIX "${CMAKE_INSTALL_PREFIX}")
set(CPACK_PACKAGE_VERSION "${APSIOD_PACKAGE_VERSION}")
set(CPACK_STRIP_FILES ON)
set(CPACK_DEB_COMPONENT_INSTALL ON)
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_RELEASE 1)
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "Ivan Ryabov <abbyssoul@users.noreply.github.com>")
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_CONTROL_STRICT_PERMISSION ON)

set(CPACK_DEBIAN_DAEMON_PACKAGE_NAME apsiod)
set(CPACK_DEBIAN_DAEMON_PACKAGE_SECTION net)
set(CPACK_DEBIAN_DAEMON_PACKAGE_DEPENDS systemd)
set(CPACK_DEBIAN_DAEMON_PACKAGE_SUGGESTS apsiod-client)
set(CPACK_COMPONENT_DAEMON_DESCRIPTION "9P file server, encrypted by TLS
Shares directories over the network with the 9P protocol and TLS 1.3. Each
daemon runs as the user whose files it serves. A gateway without access to
files lets many users in through one port.")
set(CPACK_DEBIAN_DAEMON_PACKAGE_CONTROL_EXTRA
  "${PACKAGING_DIR}/debian/daemon/postinst;${PACKAGING_DIR}/debian/daemon/prerm;${PACKAGING_DIR}/debian/daemon/postrm")

set(CPACK_DEBIAN_CLIENT_PACKAGE_NAME apsiod-client)
set(CPACK_DEBIAN_CLIENT_PACKAGE_SECTION net)
set(CPACK_DEBIAN_CLIENT_PACKAGE_DEPENDS fuse3)
set(CPACK_COMPONENT_CLIENT_DESCRIPTION "mount 9P file servers over TLS
mount.9pfuse mounts as a normal user, with FUSE. It sends requests together,
which makes work with many small files quick.

mount.9ps connects the 9P client of the Linux kernel to a server over TLS,
which that can not do by itself.")

set(CPACK_PRE_BUILD_SCRIPTS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/debian-files.cmake")
include(CPack)
