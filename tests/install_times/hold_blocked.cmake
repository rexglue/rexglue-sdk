# Calls rexglue_install_hold with an entry that cannot be moved aside.
# Run with cmake -DREXGLUE_ROOT=<root> -DROOT=<folder> -P hold_blocked.cmake

cmake_minimum_required(VERSION 3.25)
include(${REXGLUE_ROOT}/cmake/rexglue_install_times.cmake)
rexglue_install_hold("${ROOT}" first blocked/)
