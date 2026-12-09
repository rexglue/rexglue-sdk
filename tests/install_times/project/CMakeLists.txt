cmake_minimum_required(VERSION 3.25)
project(install_times NONE)

include(${REXGLUE_ROOT}/cmake/rexglue_install_times.cmake)

set(_replace include/rex)
set(_keep include/extra.h include/extra_same.h lib/cmake/package)
rexglue_install_times_begin(REPLACE ${_replace} KEEP ${_keep})
install(DIRECTORY ${SOURCE_DIR}/rex DESTINATION include)
install(FILES ${SOURCE_DIR}/extra.h ${SOURCE_DIR}/extra_same.h DESTINATION include)
install(DIRECTORY ${SOURCE_DIR}/package/ DESTINATION lib/cmake/package)
rexglue_install_times_end(REPLACE ${_replace} KEEP ${_keep})
