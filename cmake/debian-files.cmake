# CPack runs this before it makes the packages: Debian wants manual pages compressed, and a list of changes.
string(TIMESTAMP date "%a, %d %b %Y %H:%M:%S +0000" UTC)  # That of SOURCE_DATE_EPOCH, if it is set
set(names "daemon=apsiod" "client=apsiod-client")
foreach(name IN LISTS names)
  string(REGEX REPLACE "=.*" "" component "${name}")
  string(REGEX REPLACE ".*=" "" package "${name}")
  set(root "${CPACK_TEMPORARY_INSTALL_DIRECTORY}/${component}/usr/share")
  if(NOT IS_DIRECTORY "${root}")
    continue()
  endif()
  set(changes "${root}/doc/${package}/changelog.Debian")
  file(WRITE "${changes}" "${package} (${CPACK_PACKAGE_VERSION}-${CPACK_DEBIAN_PACKAGE_RELEASE}) stable; urgency=medium

  * See ${CPACK_PACKAGE_HOMEPAGE_URL}/releases

 -- ${CPACK_DEBIAN_PACKAGE_MAINTAINER}  ${date}
")
  file(GLOB pages "${root}/man/man*/*.[0-9]")
  execute_process(COMMAND gzip -9n ${pages} "${changes}" RESULT_VARIABLE result)
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "The files of ${package} could not be compressed")
  endif()
endforeach()
