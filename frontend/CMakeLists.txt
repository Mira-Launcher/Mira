#The Qt frontend : a cover - art library grid(LibraryWindow).See
#docs / backend.md for what it still grows into : a tray - capable process
#that can supervise mirad itself when systemd isn't managing it.
#It is a separate binary and a separate CMake project scope
#from mira_core : the frontend talks to the daemon exclusively over the REST
#API in docs / api.md, never by linking backend code directly.
#
#cmake_minimum_required + project() here are what let this directory also
#be configured standalone(cmake - S frontend - B frontend / build), for
#frontend - only iteration without touching the backend build at all, not
#required when pulled in via the root's add_subdirectory(frontend), but
#harmless there too(a nested project() just declares a sub - project).
cmake_minimum_required(VERSION 3.20)
project(mira-gui LANGUAGES CXX)

find_package(Qt6 6.5 QUIET COMPONENTS Widgets DBus Network Multimedia)

if(NOT Qt6_FOUND)
  message(STATUS "Qt6 (>= 6.5, Widgets, Multimedia) not found, skipping mira-gui. "
                 "The backend (mirad, mira) does not depend on it.")
  return()
endif()

message(STATUS "Qt6 ${Qt6_VERSION} found, building mira-gui")

qt_standard_project_setup()

#The Qt and standard headers most files include, parsed once.
set(MIRA_GUI_PCH
  <QString> <QStringList> <QObject> <QWidget> <QLabel> <QPushButton> <QVBoxLayout> <QHBoxLayout>
  <QPointer> <QTimer> <QHash> <QSet> <algorithm> <functional> <map> <memory> <optional> <string> <vector>)

#The component library and the theme it draws with, as a library of its own : it links nothing
#else of the GUI, so a component that reaches into feature code fails to build.
file(GLOB MIRA_GUI_COMPONENT_SOURCES CONFIGURE_DEPENDS
  components/*.cpp components/*.h components/paint/*.cpp components/paint/*.h theme/*.cpp
  theme/*.h)
qt_add_library(mira_gui_components STATIC ${MIRA_GUI_COMPONENT_SOURCES})
target_include_directories(mira_gui_components PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mira_gui_components PUBLIC Qt6::Widgets Qt6::DBus PRIVATE mira_third_party)
target_compile_features(mira_gui_components PUBLIC cxx_std_20)
if(MIRA_PCH)
  target_precompile_headers(mira_gui_components PRIVATE ${MIRA_GUI_PCH})
endif()
if(TARGET mira_glibc_compat)
  target_link_libraries(mira_gui_components PRIVATE mira_glibc_compat)
endif()
# Links every object of the library on its own, so a call into feature code is an undefined
# symbol here instead of resolving quietly inside mira-gui.
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/components_link_check.cpp "int main() { return 0; }\n")
add_executable(mira_gui_components_check ${CMAKE_CURRENT_BINARY_DIR}/components_link_check.cpp)
target_link_libraries(mira_gui_components_check PRIVATE
  "$<LINK_LIBRARY:WHOLE_ARCHIVE,mira_gui_components>" mira_third_party)

# Each folder is one area of the GUI; docs/frontend.md lists what each holds.
set(MIRA_GUI_DIRS
  activity app bigscreen client client/api dialogs downloads game library runners settings setup sidebar sources system tags updates window)
set(MIRA_GUI_SOURCES main.cpp)
foreach(dir IN LISTS MIRA_GUI_DIRS)
  file(GLOB dir_sources CONFIGURE_DEPENDS ${dir}/*.cpp ${dir}/*.h)
  list(APPEND MIRA_GUI_SOURCES ${dir_sources})
endforeach()

# What the app and its tests both use, compiled once for both.
file(GLOB MIRA_GUI_API_SOURCES CONFIGURE_DEPENDS client/api/*.cpp)
set(MIRA_GUI_SHARED_SOURCES ${MIRA_GUI_API_SOURCES}
  activity/DownloadTracker.cpp
  app/DaemonSupervisor.cpp
  app/DesktopController.cpp
  app/ErrorHelp.cpp
  app/PageShortcuts.cpp
  bigscreen/GamepadInput.cpp
  client/EventHub.cpp
  client/EventStream.cpp
  client/Events.cpp
  client/Jobs.cpp
  client/JsonMapping.cpp
  client/Transport.cpp
  downloads/LinkText.cpp
  game/CardColumns.cpp
  game/GamePanel.cpp
  game/HeroBackdrop.cpp
  game/SavesText.cpp
  library/ArtworkStore.cpp
  library/PaintedCovers.cpp
  library/CoverArt.cpp
  library/GameLibraryModel.cpp
  library/LibrarySort.cpp
  library/OwnedTitles.cpp
  library/RemovedGames.cpp
  library/PlayChoices.cpp
  library/TitleRatings.cpp
  library/ZoomSettle.cpp
  settings/SettingsNav.cpp
  settings/SettingsSearch.cpp
  setup/SetupFlow.cpp
  sources/Sources.cpp
  updates/UpdateRows.cpp)
list(TRANSFORM MIRA_GUI_SHARED_SOURCES PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/ REGEX "^[^/]")
qt_add_library(mira_gui_shared STATIC ${MIRA_GUI_SHARED_SOURCES})
target_link_libraries(mira_gui_shared PUBLIC mira_gui_components Qt6::Widgets Qt6::DBus Qt6::Network
  mira_third_party)
target_compile_features(mira_gui_shared PUBLIC cxx_std_20)
# Header-only parts of mirad: the error codes it answers with (src/api/ErrorCodes.h) and TrimHeap
# (src/core/Memory.h).
target_include_directories(mira_gui_shared PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../src/api
  ${CMAKE_CURRENT_SOURCE_DIR}/../src/core)
target_compile_options(mira_gui_shared PRIVATE -Wall -Wextra)
if(MIRA_PCH)
  target_precompile_headers(mira_gui_shared PRIVATE ${MIRA_GUI_PCH})
endif()
if(TARGET mira_glibc_compat)
  target_link_libraries(mira_gui_shared PRIVATE mira_glibc_compat)
endif()
# The build mirad must match: one of another build is replaced. MIRA_COMMIT is the root project's.
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/app/DaemonSupervisor.cpp PROPERTIES
  COMPILE_DEFINITIONS "MIRA_VERSION=\"${CMAKE_PROJECT_VERSION}\";MIRA_COMMIT=\"${MIRA_COMMIT}\"")
list(REMOVE_ITEM MIRA_GUI_SOURCES ${MIRA_GUI_SHARED_SOURCES})

qt_add_executable(mira-gui ${MIRA_GUI_SOURCES})

# The placeholder app icon, embedded so mira-gui has a window/taskbar icon
# regardless of whether it's installed (packaging/mira.desktop's Icon=mira
# is the separate, install-time path via the hicolor theme; see the root
# CMakeLists.txt's install() rules for that copy).
set(MIRA_ICON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../packaging/icons/hicolor")
qt_add_resources(mira-gui "icons"
  PREFIX "/icons"
  BASE "${MIRA_ICON_DIR}"
  FILES
    "${MIRA_ICON_DIR}/16x16/apps/mira.png"
    "${MIRA_ICON_DIR}/32x32/apps/mira.png"
    "${MIRA_ICON_DIR}/48x48/apps/mira.png"
    "${MIRA_ICON_DIR}/64x64/apps/mira.png"
    "${MIRA_ICON_DIR}/128x128/apps/mira.png"
    "${MIRA_ICON_DIR}/256x256/apps/mira.png"
)

# Sources' logos (sources/logos/SOURCES.md).
file(GLOB MIRA_SOURCE_LOGOS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/sources/logos/*.png")
qt_add_resources(mira-gui "logos"
  PREFIX "/logos"
  BASE "${CMAKE_CURRENT_SOURCE_DIR}/sources/logos"
  FILES ${MIRA_SOURCE_LOGOS}
)

# The stylesheet and the themes that fill it in (theme/Theme.cpp). Embedded so a
# build tree, an AppImage and an installed copy all theme themselves the same
# way; a user's own themes, and edits to these, are read from ~/.config/mira/themes at run time.
qt_add_resources(mira-gui "themes"
  PREFIX "/themes"
  BASE "${CMAKE_CURRENT_SOURCE_DIR}/themes"
  FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/themes/base.qss"
    "${CMAKE_CURRENT_SOURCE_DIR}/themes/mira-dark.toml"
    "${CMAKE_CURRENT_SOURCE_DIR}/themes/mira-light.toml"
)

# mira_third_party is header-only (httplib.h, json.hpp) and carries no
# backend code, so linking it does not violate the "never link mira_core"
# rule in docs/backend.md: it's the same REST-client toolkit `mira`
# uses, not a shortcut past the API.
target_link_libraries(mira-gui PRIVATE mira_gui_shared mira_gui_components Qt6::Widgets Qt6::DBus Qt6::Network Qt6::Multimedia mira_third_party Threads::Threads)
target_compile_features(mira-gui PRIVATE cxx_std_20)

# Optional: lets big screen focus a game's X11/XWayland window as it opens.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(XCB QUIET IMPORTED_TARGET xcb)
endif()
if(XCB_FOUND)
  target_link_libraries(mira-gui PRIVATE PkgConfig::XCB)
  target_compile_definitions(mira-gui PRIVATE MIRA_HAVE_XCB)
endif()

if(MIRA_PCH)
  target_precompile_headers(mira-gui PRIVATE ${MIRA_GUI_PCH})
endif()
if(TARGET mira_glibc_compat)
  target_link_libraries(mira-gui PRIVATE mira_glibc_compat)
endif()

# The version the About panel shows. CMAKE_PROJECT_VERSION is the root
# project's, which a standalone frontend configure does not have.
set(MIRA_GUI_VERSION "${CMAKE_PROJECT_VERSION}")
if(NOT MIRA_GUI_VERSION)
  set(MIRA_GUI_VERSION "dev")
endif()
target_compile_definitions(mira-gui PRIVATE MIRA_VERSION="${MIRA_GUI_VERSION}")

set_target_properties(mira-gui PROPERTIES
  WIN32_EXECUTABLE OFF
  MACOSX_BUNDLE OFF
)

# Frontend unit tests. Deliberately its own executable rather than more
# files in the root's tests/: that target links mira_core, and a frontend
# test that could reach backend code would be able to "pass" against an
# implementation the real mira-gui never talks to. This one links only the
# header-only third-party deps the client itself uses.
#
# Only the layers with no Qt event loop and no socket in them are covered
# here: client/JsonMapping (JSON <-> Types.h) and the parts of the client
# that are pure functions. Anything needing a live mirad is exercised
# against the real daemon instead; see docs/backend.md.
file(GLOB MIRA_GUI_TEST_SOURCES CONFIGURE_DEPENDS tests/*.cpp)
add_executable(mira_gui_tests ${MIRA_GUI_TEST_SOURCES})
target_include_directories(mira_gui_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
qt_add_resources(mira_gui_tests "test_themes"
  PREFIX "/themes"
  BASE "${CMAKE_CURRENT_SOURCE_DIR}/themes"
  FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/themes/mira-dark.toml"
    "${CMAKE_CURRENT_SOURCE_DIR}/themes/mira-light.toml"
)
# Widgets for the game model's headers (its roles are the tile delegate's), theme colors and
# the tests that open a window (offscreen).
# Test for QAbstractItemModelTester, which checks the models' row signals.
find_package(Qt6 REQUIRED COMPONENTS Test)
target_link_libraries(mira_gui_tests PRIVATE mira_gui_shared mira_gui_components mira_third_party Qt6::Widgets Qt6::Test)
target_compile_features(mira_gui_tests PRIVATE cxx_std_20)
target_compile_options(mira_gui_tests PRIVATE -Wall -Wextra)
if(MIRA_PCH)
  # The app's headers (see above): the tests compile many of the same files and parsed Qt for each.
  target_precompile_headers(mira_gui_tests PRIVATE ${MIRA_GUI_PCH})
endif()
add_test(NAME frontend_unit COMMAND mira_gui_tests)

include(GNUInstallDirs)
install(TARGETS mira-gui RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
