set(CMAKE_FOLDER "tests/samples")

add_executable(rex-sample-console console_app.cpp)
rexglue_link_host_allocator(rex-sample-console)
target_link_libraries(rex-sample-console PRIVATE rexapp)
set_target_properties(
  rex-sample-console PROPERTIES RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexkernel>
)

add_executable(rex-sample-title WIN32 title_app.cpp)
rexglue_link_host_allocator(rex-sample-title)
target_link_libraries(rex-sample-title PRIVATE rexapp)
set_target_properties(
  rex-sample-title PROPERTIES RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexkernel>
)

add_executable(rex-sample-app-main app_main.cpp)
rexglue_link_host_allocator(rex-sample-app-main)
target_link_libraries(rex-sample-app-main PRIVATE rexapp)
set_target_properties(
  rex-sample-app-main PROPERTIES RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexkernel>
)

add_executable(rex-sample-title-main WIN32 title_app_main.cpp)
rexglue_link_host_allocator(rex-sample-title-main)
target_link_libraries(rex-sample-title-main PRIVATE rexapp)
set_target_properties(
  rex-sample-title-main PROPERTIES RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexkernel>
)

# Runs from a folder of its own, with every library and a project module in the lib folder there
if (NOT ANDROID)
  add_executable(rex-sample-library-folder library_folder_app.cpp)
  target_link_libraries(rex-sample-library-folder PRIVATE rexapp)
  set_target_properties(
    rex-sample-library-folder PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                                         "${CMAKE_CURRENT_BINARY_DIR}/library_folder/$<CONFIG>"
  )
  rexglue_configure_target(rex-sample-library-folder LIBRARY_FOLDER lib)
  rexglue_add_module(rex-sample-module sample_module.cpp)
  target_compile_definitions(
    rex-sample-library-folder PRIVATE SDL3_DRIVER_FILE="$<TARGET_FILE_NAME:rexhid-sdl3>"
                                      SAMPLE_MODULE_FILE="$<TARGET_FILE_NAME:rex-sample-module>"
  )
  add_test(NAME library_folder_runs COMMAND rex-sample-library-folder)
endif ()
