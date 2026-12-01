# `cmake --build <preset> --target appimage` -> build/<preset>/appimage/Mira-x86_64.AppImage, and
# `--target packages` -> the same plus the .deb and the .rpm.
#
# Builds inside an Ubuntu 22.04 container (packaging/appimage/Dockerfile), so the Qt and other
# libraries bundled need glibc 2.35 instead of whatever the host has. `appimage-host` and
# `packages-host` bundle the host's libraries instead, which only run on distributions as new as it.
#
# Needs docker or podman. Nothing else is needed on the host, not even Qt. The first run builds the
# image (Qt is downloaded into it); later runs reuse it.

find_program(MIRA_CONTAINER_ENGINE NAMES podman docker)
if(NOT MIRA_CONTAINER_ENGINE)
  message(STATUS "docker or podman not found, skipping the 'appimage' and 'packages' targets (appimage-host builds without one)")
  return()
endif()

# "host" lets the build use the host's network, for a container engine with no bridge network.
set(MIRA_CONTAINER_NETWORK "" CACHE STRING "Value for --network when building and running the container")
set(MIRA_CONTAINER_NETWORK_ARGS "")
if(MIRA_CONTAINER_NETWORK)
  set(MIRA_CONTAINER_NETWORK_ARGS --network "${MIRA_CONTAINER_NETWORK}")
endif()

set(MIRA_CONTAINER_IMAGE "mira-appimage-builder")
set(MIRA_CONTAINER_OUT "${CMAKE_BINARY_DIR}/appimage")
# Kept between runs, so only what changed is compiled again.
set(MIRA_CONTAINER_BUILD "${CMAKE_BINARY_DIR}/appimage-container-build")
set(MIRA_CONTAINER_CCACHE "${CMAKE_BINARY_DIR}/appimage-container-ccache")

# The files the container writes belong to the user who ran the build, not root.
execute_process(COMMAND id -u OUTPUT_VARIABLE MIRA_UID OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND id -g OUTPUT_VARIABLE MIRA_GID OUTPUT_STRIP_TRAILING_WHITESPACE)
if(MIRA_CONTAINER_ENGINE MATCHES "podman$")
  set(MIRA_CONTAINER_USER_ARGS --userns=keep-id)
else()
  set(MIRA_CONTAINER_USER_ARGS --user "${MIRA_UID}:${MIRA_GID}")
endif()

# APPIMAGE_ONLY skips the .deb and .rpm, which build-in-container.sh packs after the AppImage.
function(mira_container_target name appimage_only comment)
  add_custom_target(${name}
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${MIRA_CONTAINER_OUT}" "${MIRA_CONTAINER_BUILD}" "${MIRA_CONTAINER_CCACHE}"
    COMMAND "${MIRA_CONTAINER_ENGINE}" build
            ${MIRA_CONTAINER_NETWORK_ARGS}
            -t "${MIRA_CONTAINER_IMAGE}"
            -f "${CMAKE_SOURCE_DIR}/packaging/appimage/Dockerfile"
            "${CMAKE_SOURCE_DIR}/packaging/appimage"
    COMMAND "${MIRA_CONTAINER_ENGINE}" run --rm
            ${MIRA_CONTAINER_NETWORK_ARGS}
            ${MIRA_CONTAINER_USER_ARGS}
            -e HOME=/tmp
            -e APPIMAGE_ONLY=${appimage_only}
            -v "${CMAKE_SOURCE_DIR}:/src:ro"
            -v "${MIRA_CONTAINER_OUT}:/out"
            -v "${MIRA_CONTAINER_BUILD}:/tmp/mira-build"
            -v "${MIRA_CONTAINER_CCACHE}:/tmp/ccache"
            "${MIRA_CONTAINER_IMAGE}"
            /src/packaging/appimage/build-in-container.sh
    USES_TERMINAL
    COMMENT "${comment}"
    VERBATIM)
endfunction()
mira_container_target(appimage true "Building the Mira AppImage in an Ubuntu 22.04 container")
mira_container_target(packages false "Building the Mira AppImage, .deb and .rpm in an Ubuntu 22.04 container")
