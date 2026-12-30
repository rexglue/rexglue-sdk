set(CMAKE_FOLDER "tests/samples")

# The modules of a tool, and those of a title, which adds the systems a title app requires
set(_rex_sample_tool_modules rex::filesystem rex::xam rex::xbdm rex::kernel)
set(_rex_sample_title_modules ${_rex_sample_tool_modules} rex::hid rex::apu rex::ui rex::gpu)

# Links rexapp and lists the modules of a sample that runs next to the SDK libraries.
function (rex_sample_target target_name)
  target_link_libraries(${target_name} PRIVATE rexapp)
  rexglue_configure_target(
    ${target_name}
    NO_COPY
    REQUIRED_MODULES ${ARGN}
  )
  set_target_properties(
    ${target_name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexkernel>
  )
endfunction ()

add_executable(rex-sample-console console_app.cpp)
rex_sample_target(rex-sample-console ${_rex_sample_tool_modules})

add_executable(rex-sample-title WIN32 title_app.cpp)
rex_sample_target(rex-sample-title ${_rex_sample_title_modules})

add_executable(rex-sample-app-main app_main.cpp)
rex_sample_target(rex-sample-app-main ${_rex_sample_tool_modules})

add_executable(rex-sample-title-main WIN32 title_app_main.cpp)
rex_sample_target(rex-sample-title-main ${_rex_sample_title_modules})

# Runs from a folder of its own, with every library and a project module in the lib folder there
if (NOT ANDROID)
  add_executable(rex-sample-library-folder library_folder_app.cpp)
  target_link_libraries(rex-sample-library-folder PRIVATE rexapp)
  set_target_properties(
    rex-sample-library-folder PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                                         "${CMAKE_CURRENT_BINARY_DIR}/library_folder/$<CONFIG>"
  )
  rexglue_add_module(rex-sample-module sample_module.cpp)
  rexglue_add_module(rex-sample-compiled-module COMPILED_IN sample_module.cpp)
  foreach (_module IN ITEMS rex-sample-module rex-sample-compiled-module)
    target_compile_definitions(${_module} PRIVATE SAMPLE_MODULE_NAME="${_module}")
  endforeach ()
  rexglue_configure_target(
    rex-sample-library-folder
    LIBRARY_FOLDER lib
    REQUIRED_MODULES ${_rex_sample_tool_modules} rex::hid rex-sample-compiled-module
    SUPPORTED_DRIVERS rex::hid-sdl3
    ON_DEMAND_MODULES rex-sample-module
  )
  target_compile_definitions(
    rex-sample-library-folder PRIVATE SDL3_DRIVER_FILE="$<TARGET_FILE_NAME:rexhid-sdl3>"
                                      SAMPLE_MODULE_FILE="$<TARGET_FILE_NAME:rex-sample-module>"
  )
  add_test(NAME library_folder_runs COMMAND rex-sample-library-folder --hid.drivers=none)
endif ()
