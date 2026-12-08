cmake_minimum_required(VERSION 3.10)
project(webos-sonos-osd C CXX)
set(CMAKE_CXX_STANDARD 11)
find_package(PkgConfig REQUIRED)
pkg_check_modules(GLIB REQUIRED glib-2.0)
pkg_check_modules(FREETYPE REQUIRED freetype2)
pkg_check_modules(JSONC REQUIRED json-c)
add_executable(webos-sonos-osd
    src/main.cpp
    src/webos-shell-protocol.c)
set_source_files_properties(src/webos-shell-protocol.c PROPERTIES LANGUAGE C)
target_include_directories(webos-sonos-osd PRIVATE
    ${GLIB_INCLUDE_DIRS} ${FREETYPE_INCLUDE_DIRS} ${JSONC_INCLUDE_DIRS}
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(webos-sonos-osd
    wayland-client ${GLIB_LIBRARIES} ${FREETYPE_LIBRARIES} ${JSONC_LIBRARIES}
    luna-service2 rt pthread stdc++)
