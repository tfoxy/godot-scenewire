# Windows version resources for the shipped DLLs. The caller enables the RC language first
# (enable_language must run at directory scope). The version is read from the repository's
# package.json, the single source for every Scenewire DLL; render-stream/rs-net/build.rs reads the
# same file and fills the same template.
get_filename_component(GRC_VERSION_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(GRC_VERSION_PACKAGE_JSON "${GRC_VERSION_REPO_ROOT}/package.json")
set(GRC_VERSION_RC_TEMPLATE "${CMAKE_CURRENT_LIST_DIR}/windows-version.rc.in")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${GRC_VERSION_PACKAGE_JSON}" "${GRC_VERSION_RC_TEMPLATE}")
file(READ "${GRC_VERSION_PACKAGE_JSON}" grc_version_package)
string(JSON SCENEWIRE_VERSION GET "${grc_version_package}" version)
# FILEVERSION/PRODUCTVERSION are four 16-bit numbers; a pre-release or build suffix stays in the
# string fields only.
if(NOT SCENEWIRE_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)([-+][0-9A-Za-z.+-]+)?$")
  message(FATAL_ERROR "package.json version '${SCENEWIRE_VERSION}' is not MAJOR.MINOR.PATCH[-pre][+build]")
endif()
foreach(part IN ITEMS 1 2 3)
  if(CMAKE_MATCH_${part} GREATER 65535)
    message(FATAL_ERROR "package.json version '${SCENEWIRE_VERSION}' has a part above 65535")
  endif()
endforeach()
set(SCENEWIRE_VERSION_COMMAS "${CMAKE_MATCH_1},${CMAKE_MATCH_2},${CMAKE_MATCH_3},0")

# grc_windows_version(<target> <file name> <description>): link a VERSIONINFO resource into
# <target>. <file name> must be the linked file's name; scripts/w-version.py checks it.
function(grc_windows_version target file_name description)
  set(SCENEWIRE_FILE_NAME "${file_name}")
  get_filename_component(SCENEWIRE_INTERNAL_NAME "${file_name}" NAME_WE)
  set(SCENEWIRE_FILE_DESCRIPTION "${description}")
  set(rc "${CMAKE_CURRENT_BINARY_DIR}/${target}-version.rc")
  configure_file("${GRC_VERSION_RC_TEMPLATE}" "${rc}" @ONLY)
  target_sources(${target} PRIVATE "${rc}")
endfunction()
