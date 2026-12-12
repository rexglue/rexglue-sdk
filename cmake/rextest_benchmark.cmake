# Runs the benchmark cases of unit_tests with full sampling and writes one CSV file. The
# rextest_benchmark_all target runs it as
#   cmake -DUNIT_TESTS=<unit_tests> -DCONFIG=<config> -DOUTPUT_DIR=<folder> -DSOURCE_DIR=<folder>
#         -DFILTER=<Catch2 filter> -DSAMPLES=<count> -DSDK_VERSION=<version> -DCOMPILER=<text>
#         [-DWARMUP_MS=<ms>] [-DHIGH_PRIORITY=ON] -P rextest_benchmark.cmake
# WARMUP_MS is the warm up time of each benchmark and defaults to the 100 ms of Catch2.
# HIGH_PRIORITY runs unit_tests in the high priority class on Windows, and at nice -10 on Linux when
# the user may lower the niceness. It does nothing on macOS.
# Catch2 prints its table to the terminal and writes the same results as XML. The CSV has one row
# per benchmark, in the order of the XML file, and its times are nanoseconds. Every row repeats the
# columns of the host, so files of many machines can be appended as they are. A run writes new files
# named after the commit, the configuration and the time, so runs never overwrite each other. The
# cpu column is the registry value of the processor name on Windows, the first model name line of
# /proc/cpuinfo on Linux and the sysctl brand string on macOS. The power columns are probed once
# before the run, and a run on battery prints a warning. The schema column is 2. Raise it whenever a
# column is added, removed or renamed.
#
# The parse only mode turns an existing Catch2 XML file into the CSV and runs and probes nothing:
#   cmake -DINPUT_XML=<xml> -DCSV_OUT=<csv> -DCONFIG=<config> -DSDK_VERSION=<version>
#         -DCOMPILER=<text> [-DHOST_OVERRIDE_<NAME>=<text>]... -P rextest_benchmark.cmake
# NAME is COMMIT, COMMIT_DIRTY, RUN_UTC, CPU, LOGICAL_CORES, MEMORY_MB, OS, OS_VERSION, OS_BUILD,
# ARCH, ARCH_NORM, PRIORITY, POWER_SOURCE, POWER_PROFILE or CPU_GOVERNOR. A host column without its
# override is unknown, and the commit and commit_dirty columns are empty.

if (NOT DEFINED CMAKE_SCRIPT_MODE_FILE)
  message(FATAL_ERROR "rextest_benchmark.cmake runs only as a script, with -P")
endif ()

if (DEFINED INPUT_XML)
  set(PARSE_ONLY TRUE)
  set(REQUIRED_ARGS CONFIG SDK_VERSION COMPILER INPUT_XML CSV_OUT)
else ()
  set(PARSE_ONLY FALSE)
  set(REQUIRED_ARGS
      UNIT_TESTS
      CONFIG
      OUTPUT_DIR
      SOURCE_DIR
      FILTER
      SAMPLES
      SDK_VERSION
      COMPILER
  )
endif ()
foreach (_required IN LISTS REQUIRED_ARGS)
  if (NOT DEFINED ${_required})
    message(
      FATAL_ERROR
        "usage: -DUNIT_TESTS=<exe> -DCONFIG=<config> -DOUTPUT_DIR=<folder> -DSOURCE_DIR=<folder> "
        "-DFILTER=<filter> -DSAMPLES=<count> -DSDK_VERSION=<version> -DCOMPILER=<text> "
        "-P rextest_benchmark.cmake\n"
        "or: -DINPUT_XML=<xml> -DCSV_OUT=<csv> -DCONFIG=<config> -DSDK_VERSION=<version> "
        "-DCOMPILER=<text> [-DHOST_OVERRIDE_<NAME>=<text>]... -P rextest_benchmark.cmake"
    )
  endif ()
endforeach ()

if (CONFIG STREQUAL "Debug")
  message(STATUS "Warning: Debug figures do not describe the speed of the SDK, use Release")
endif ()

if (PARSE_ONLY)
  set(XML_FILE "${INPUT_XML}")
  set(CSV_FILE "${CSV_OUT}")
  if (NOT EXISTS "${XML_FILE}")
    message(FATAL_ERROR "no XML file at ${XML_FILE}")
  endif ()
  set(COMMIT "")
  if (DEFINED HOST_OVERRIDE_COMMIT)
    set(COMMIT "${HOST_OVERRIDE_COMMIT}")
  endif ()
  set(COMMIT_DIRTY "")
  if (DEFINED HOST_OVERRIDE_COMMIT_DIRTY)
    set(COMMIT_DIRTY "${HOST_OVERRIDE_COMMIT_DIRTY}")
  endif ()
  # Each override sets the variable of its column
  foreach (
    _override IN
    ITEMS RUN_UTC:RUN_UTC
          CPU:HOST_CPU
          LOGICAL_CORES:HOST_LOGICAL_CORES
          MEMORY_MB:HOST_MEMORY_MB
          OS:HOST_OS
          OS_VERSION:HOST_OS_VERSION
          OS_BUILD:HOST_OS_BUILD
          ARCH:HOST_ARCH
          ARCH_NORM:HOST_ARCH_NORM
          PRIORITY:HOST_PRIORITY
          POWER_SOURCE:HOST_POWER_SOURCE
          POWER_PROFILE:HOST_POWER_PROFILE
          CPU_GOVERNOR:HOST_CPU_GOVERNOR
  )
    string(REPLACE ":" ";" _pair "${_override}")
    list(GET _pair 0 _name)
    list(GET _pair 1 _variable)
    if (DEFINED HOST_OVERRIDE_${_name})
      set(${_variable} "${HOST_OVERRIDE_${_name}}")
    else ()
      set(${_variable} unknown)
    endif ()
  endforeach ()
else ()
  if (NOT EXISTS "${UNIT_TESTS}")
    message(FATAL_ERROR "unit_tests is not built: ${UNIT_TESTS}")
  endif ()

  set(COMMIT "")
  set(COMMIT_DIRTY "")
  find_program(GIT_TOOL git)
  if (GIT_TOOL)
    execute_process(
      COMMAND "${GIT_TOOL}" rev-parse --short HEAD
      WORKING_DIRECTORY "${SOURCE_DIR}"
      OUTPUT_VARIABLE COMMIT
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE GIT_RESULT
      ERROR_QUIET
    )
    if (NOT GIT_RESULT EQUAL 0)
      set(COMMIT "")
    endif ()
  endif ()
  # The status leaves the index unwritten, so a run never races a git tool of the user
  if (NOT COMMIT STREQUAL "")
    execute_process(
      COMMAND "${GIT_TOOL}" --no-optional-locks status --porcelain --untracked-files=no
      WORKING_DIRECTORY "${SOURCE_DIR}"
      OUTPUT_VARIABLE GIT_STATUS
      RESULT_VARIABLE GIT_RESULT
      ERROR_QUIET
    )
    if (GIT_RESULT EQUAL 0 AND GIT_STATUS STREQUAL "")
      set(COMMIT_DIRTY 0)
    elseif (GIT_RESULT EQUAL 0)
      set(COMMIT_DIRTY 1)
    endif ()
  endif ()

  string(TIMESTAMP RUN_UTC "%Y-%m-%dT%H:%M:%SZ" UTC)
  string(REGEX REPLACE "[-:]" "" RUN_STAMP "${RUN_UTC}")
  if (COMMIT STREQUAL "")
    set(NAME_COMMIT nogit)
  else ()
    set(NAME_COMMIT "${COMMIT}")
  endif ()
  set(FILE_STEM "${OUTPUT_DIR}/rextest-benchmark-${NAME_COMMIT}-${CONFIG}-${RUN_STAMP}")
  set(XML_FILE "${FILE_STEM}.xml")
  set(CSV_FILE "${FILE_STEM}.csv")
  file(MAKE_DIRECTORY "${OUTPUT_DIR}")

  # The CPU name comes from the system, since the query of CMake gives a core count and a family
  # text
  set(HOST_CPU "")
  if (CMAKE_HOST_WIN32)
    cmake_host_system_information(
      RESULT HOST_CPU QUERY WINDOWS_REGISTRY "HKLM/HARDWARE/DESCRIPTION/System/CentralProcessor/0"
                            VALUE "ProcessorNameString" ERROR_VARIABLE CPU_ERROR
    )
  elseif (CMAKE_HOST_APPLE)
    execute_process(
      COMMAND sysctl -n machdep.cpu.brand_string
      OUTPUT_VARIABLE HOST_CPU
      ERROR_QUIET
    )
  elseif (EXISTS /proc/cpuinfo)
    file(
      STRINGS /proc/cpuinfo CPU_LINES
      REGEX "^model name"
      LIMIT_COUNT 1
    )
    string(REGEX REPLACE "^[^:]*:" "" HOST_CPU "${CPU_LINES}")
  endif ()
  string(REGEX REPLACE " +" " " HOST_CPU "${HOST_CPU}")
  string(STRIP "${HOST_CPU}" HOST_CPU)
  if (HOST_CPU STREQUAL "")
    set(HOST_CPU unknown)
  endif ()
  cmake_host_system_information(RESULT HOST_LOGICAL_CORES QUERY NUMBER_OF_LOGICAL_CORES)
  cmake_host_system_information(RESULT HOST_MEMORY_MB QUERY TOTAL_PHYSICAL_MEMORY)
  cmake_host_system_information(RESULT HOST_OS QUERY OS_NAME)
  cmake_host_system_information(RESULT HOST_OS_VERSION QUERY OS_RELEASE)
  cmake_host_system_information(RESULT HOST_ARCH QUERY OS_PLATFORM)
  if (HOST_OS MATCHES "^(MINGW|MSYS)")
    message(STATUS "Warning: use the native CMake, the MSYS2 CMake reports a wrong OS and memory")
  endif ()

  # The build number of the system
  set(HOST_OS_BUILD unknown)
  if (CMAKE_HOST_WIN32)
    cmake_host_system_information(RESULT _os_version QUERY OS_VERSION)
    if (_os_version MATCHES "Build ([0-9]+)")
      set(HOST_OS_BUILD "${CMAKE_MATCH_1}")
    endif ()
  elseif (CMAKE_HOST_APPLE)
    execute_process(
      COMMAND sw_vers -buildVersion
      OUTPUT_VARIABLE _os_build
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE _os_result
      ERROR_QUIET
    )
    if (_os_result EQUAL 0 AND NOT _os_build STREQUAL "")
      set(HOST_OS_BUILD "${_os_build}")
    endif ()
  else ()
    # A build id names a release more exactly than the version, as on SteamOS
    cmake_host_system_information(RESULT _distrib_id QUERY DISTRIB_ID)
    cmake_host_system_information(RESULT _distrib_version QUERY DISTRIB_VERSION_ID)
    cmake_host_system_information(RESULT _distrib_build QUERY DISTRIB_BUILD_ID)
    if (NOT _distrib_build STREQUAL "")
      set(_distrib_version "${_distrib_build}")
    endif ()
    set(HOST_OS_BUILD "${_distrib_id} ${_distrib_version} kernel ${HOST_OS_VERSION}")
    string(REGEX REPLACE " +" " " HOST_OS_BUILD "${HOST_OS_BUILD}")
    string(STRIP "${HOST_OS_BUILD}" HOST_OS_BUILD)
  endif ()

  if (HOST_ARCH MATCHES "^(AMD64|x86_64|x64)$")
    set(HOST_ARCH_NORM x86_64)
  elseif (HOST_ARCH MATCHES "^(ARM64|aarch64|arm64)$")
    set(HOST_ARCH_NORM arm64)
  else ()
    set(HOST_ARCH_NORM "${HOST_ARCH}")
  endif ()

  # Power source, power profile and CPU governor
  set(HOST_POWER_SOURCE unknown)
  set(HOST_POWER_PROFILE unknown)
  set(HOST_CPU_GOVERNOR n/a)
  if (CMAKE_HOST_WIN32)
    find_program(POWERSHELL_TOOL powershell)
    if (POWERSHELL_TOOL)
      execute_process(
        COMMAND "${POWERSHELL_TOOL}" -NoProfile -NonInteractive -Command
                "(Get-CimInstance Win32_Battery).BatteryStatus"
        OUTPUT_VARIABLE _battery
        RESULT_VARIABLE _battery_result
        ERROR_QUIET
      )
      if (_battery_result EQUAL 0)
        # A desktop has no battery and prints nothing. 1, 4 and 5 are discharging states.
        string(STRIP "${_battery}" _battery)
        set(HOST_POWER_SOURCE ac)
        if (_battery MATCHES "^[145]([^0-9]|$)")
          set(HOST_POWER_SOURCE battery)
        endif ()
      endif ()
    endif ()
    set(_key "HKLM/SYSTEM/CurrentControlSet/Control/Power/User/PowerSchemes")
    set(_overlay_name ActiveOverlayAcPowerScheme)
    if (HOST_POWER_SOURCE STREQUAL "battery")
      set(_overlay_name ActiveOverlayDcPowerScheme)
    endif ()
    cmake_host_system_information(
      RESULT _scheme QUERY WINDOWS_REGISTRY "${_key}" VALUE ActivePowerScheme ERROR_VARIABLE _err
    )
    cmake_host_system_information(
      RESULT _overlay QUERY WINDOWS_REGISTRY "${_key}" VALUE ${_overlay_name} ERROR_VARIABLE _err
    )
    string(TOLOWER "${_scheme}" _scheme)
    string(TOLOWER "${_overlay}" _overlay)
    if (_scheme STREQUAL "381b4222-f694-41f0-9685-ff5bb260df2e")
      set(_scheme balanced)
    elseif (_scheme STREQUAL "")
      set(_scheme unknown)
    endif ()
    if (_overlay STREQUAL "ded574b5-45a0-4f42-8737-46345c09c238")
      set(_overlay best_performance)
    elseif (_overlay STREQUAL "")
      set(_overlay none)
    endif ()
    set(HOST_POWER_PROFILE "scheme:${_scheme} overlay:${_overlay}")
  elseif (CMAKE_HOST_APPLE)
    execute_process(
      COMMAND pmset -g batt
      OUTPUT_VARIABLE _battery
      ERROR_QUIET
    )
    if (_battery MATCHES "^[^\n]*'AC Power'")
      set(HOST_POWER_SOURCE ac)
    elseif (_battery MATCHES "^[^\n]*'Battery Power'")
      set(HOST_POWER_SOURCE battery)
    endif ()
    execute_process(
      COMMAND pmset -g
      OUTPUT_VARIABLE _power_settings
      RESULT_VARIABLE _power_result
      ERROR_QUIET
    )
    if (_power_settings MATCHES "lowpowermode[ \t]+1")
      set(HOST_POWER_PROFILE low_power)
      message(STATUS "Warning: low power mode is on, turn it off for stable figures")
    elseif (_power_result EQUAL 0)
      set(HOST_POWER_PROFILE normal)
    endif ()
  else ()
    # Mains online is ac, a battery without mains online is battery, and no supply at all is ac
    set(HOST_POWER_SOURCE ac)
    file(GLOB _supplies /sys/class/power_supply/*)
    set(_has_battery FALSE)
    set(_mains_online FALSE)
    foreach (_supply IN LISTS _supplies)
      if (NOT EXISTS "${_supply}/type")
        continue()
      endif ()
      file(READ "${_supply}/type" _supply_type)
      string(STRIP "${_supply_type}" _supply_type)
      # A mouse or a game controller reports a battery of scope Device
      set(_supply_scope System)
      if (EXISTS "${_supply}/scope")
        file(READ "${_supply}/scope" _supply_scope)
        string(STRIP "${_supply_scope}" _supply_scope)
      endif ()
      if (_supply_type STREQUAL "Battery" AND NOT _supply_scope STREQUAL "Device")
        set(_has_battery TRUE)
      elseif (_supply_type STREQUAL "Mains" AND EXISTS "${_supply}/online")
        file(READ "${_supply}/online" _supply_online)
        string(STRIP "${_supply_online}" _supply_online)
        if (_supply_online STREQUAL "1")
          set(_mains_online TRUE)
        endif ()
      endif ()
    endforeach ()
    if (_has_battery AND NOT _mains_online)
      set(HOST_POWER_SOURCE battery)
    endif ()

    set(_platform_profile none)
    if (EXISTS /sys/firmware/acpi/platform_profile)
      file(READ /sys/firmware/acpi/platform_profile _platform_profile)
      string(STRIP "${_platform_profile}" _platform_profile)
    endif ()
    # The index of the card varies, so the first card that has the file is used
    set(_dpm none)
    file(GLOB _dpm_files /sys/class/drm/card*/device/power_dpm_force_performance_level)
    if (_dpm_files)
      list(SORT _dpm_files)
      list(GET _dpm_files 0 _dpm_file)
      file(READ "${_dpm_file}" _dpm)
      string(STRIP "${_dpm}" _dpm)
    endif ()
    set(HOST_POWER_PROFILE "platform:${_platform_profile} dpm:${_dpm}")

    if (EXISTS /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor)
      file(READ /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor HOST_CPU_GOVERNOR)
      string(STRIP "${HOST_CPU_GOVERNOR}" HOST_CPU_GOVERNOR)
    endif ()
  endif ()
  if (HOST_POWER_SOURCE STREQUAL "battery")
    message(STATUS "Warning: the machine runs on battery, plug it in for stable figures")
  endif ()

  if (NOT DEFINED WARMUP_MS)
    set(WARMUP_MS 100)
  endif ()
  set(RUN_COMMAND
      "${UNIT_TESTS}" "${FILTER}" --benchmark-samples "${SAMPLES}" --benchmark-warmup-time
      "${WARMUP_MS}" --reporter console --reporter "xml::out=${XML_FILE}"
  )
  set(HOST_PRIORITY normal)
  if (HIGH_PRIORITY AND CMAKE_HOST_WIN32)
    set(HOST_PRIORITY high)
    # start waits for unit_tests in the console and passes on its exit code. Its first quoted
    # argument is the window title.
    list(
      PREPEND
      RUN_COMMAND
      cmd
      /c
      start
      "rextest benchmark"
      /b
      /wait
      /high
    )
  elseif (HIGH_PRIORITY AND NOT CMAKE_HOST_APPLE)
    # nice -n -10 runs the command at the same niceness when the user may not lower it, so the
    # second value tells whether it worked. sudo is never used.
    execute_process(
      COMMAND nice
      OUTPUT_VARIABLE _nice_now
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE _nice_result
      ERROR_QUIET
    )
    execute_process(
      COMMAND nice -n -10 nice
      OUTPUT_VARIABLE _nice_raised
      OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
    )
    if (_nice_result EQUAL 0
        AND _nice_now MATCHES "^-?[0-9]+$"
        AND _nice_raised MATCHES "^-?[0-9]+$"
    )
      math(EXPR _nice_expected "${_nice_now} - 10")
      if (_nice_raised EQUAL _nice_expected)
        list(PREPEND RUN_COMMAND nice -n -10)
        set(HOST_PRIORITY nice-10)
      endif ()
    endif ()
  endif ()

  get_filename_component(UNIT_TESTS_DIR "${UNIT_TESTS}" DIRECTORY)
  set(ENV{SDL_ASSERT} always_ignore)
  execute_process(
    COMMAND ${RUN_COMMAND}
    WORKING_DIRECTORY "${UNIT_TESTS_DIR}"
    RESULT_VARIABLE RUN_RESULT
  )
  if (NOT RUN_RESULT EQUAL 0)
    message(
      FATAL_ERROR "unit_tests failed with ${RUN_RESULT} for the filter '${FILTER}' with no CSV file"
    )
  endif ()
  if (NOT EXISTS "${XML_FILE}")
    message(FATAL_ERROR "unit_tests wrote no XML file at ${XML_FILE}")
  endif ()
endif ()

# Returns the text of an XML attribute value with its entities decoded. The list markers go first,
# since the semicolon of an entity is a marker until then.
function (decode_xml text out_var)
  string(REPLACE "<LB>" "[" text "${text}")
  string(REPLACE "<RB>" "]" text "${text}")
  string(REPLACE "<SEMI>" ";" text "${text}")
  string(REPLACE "&lt;" "<" text "${text}")
  string(REPLACE "&gt;" ">" text "${text}")
  string(REPLACE "&quot;" "\"" text "${text}")
  string(REPLACE "&apos;" "'" text "${text}")
  string(REPLACE "&amp;" "&" text "${text}")
  set(${out_var}
      "${text}"
      PARENT_SCOPE
  )
endfunction ()

# Returns a CSV field, quoted when it holds a comma, a quote, a line break or an outer space
function (csv_field text out_var)
  if (text MATCHES "[,\"\n\r]"
      OR text MATCHES "^ "
      OR text MATCHES " $"
  )
    string(REPLACE "\"" "\"\"" text "${text}")
    set(text "\"${text}\"")
  endif ()
  set(${out_var}
      "${text}"
      PARENT_SCOPE
  )
endfunction ()

# Returns the value of one attribute of an element line, empty when the line has none
function (read_attribute line attribute out_var)
  if (line MATCHES " ${attribute}=\"([^\"]*)\"")
    set(${out_var}
        "${CMAKE_MATCH_1}"
        PARENT_SCOPE
    )
  else ()
    set(${out_var}
        ""
        PARENT_SCOPE
    )
  endif ()
endfunction ()

# A list holds the lines, so the characters CMake reads as list syntax are replaced for the loop
file(READ "${XML_FILE}" XML_TEXT)
string(REPLACE "\r" "" XML_TEXT "${XML_TEXT}")
string(REPLACE ";" "<SEMI>" XML_TEXT "${XML_TEXT}")
string(REPLACE "[" "<LB>" XML_TEXT "${XML_TEXT}")
string(REPLACE "]" "<RB>" XML_TEXT "${XML_TEXT}")
string(REPLACE "\n" ";" XML_LINES "${XML_TEXT}")

string(ASCII 10 NL)
set(CSV_TEXT "schema,test_case,benchmark,samples,iterations,mean_ns,mean_low_ns,mean_high_ns,")
string(APPEND CSV_TEXT "std_dev_ns,outlier_variance,outliers_low_severe,outliers_high_severe,")
string(APPEND CSV_TEXT "config,commit,commit_dirty,sdk_version,compiler,os,os_version,os_build,")
string(APPEND CSV_TEXT "arch,arch_norm,cpu,logical_cores,memory_mb,priority,power_source,")
string(APPEND CSV_TEXT "power_profile,cpu_governor,run_utc${NL}")
set(HOST_COLUMNS "")
foreach (
  _value IN
  ITEMS CONFIG
        COMMIT
        COMMIT_DIRTY
        SDK_VERSION
        COMPILER
        HOST_OS
        HOST_OS_VERSION
        HOST_OS_BUILD
        HOST_ARCH
        HOST_ARCH_NORM
        HOST_CPU
        HOST_LOGICAL_CORES
        HOST_MEMORY_MB
        HOST_PRIORITY
        HOST_POWER_SOURCE
        HOST_POWER_PROFILE
        HOST_CPU_GOVERNOR
        RUN_UTC
)
  csv_field("${${_value}}" _field)
  string(APPEND HOST_COLUMNS "${_field},")
endforeach ()
string(REGEX REPLACE ",$" "" HOST_COLUMNS "${HOST_COLUMNS}")
set(ROW_COUNT 0)
set(TEST_CASE "")
set(IN_BENCHMARK FALSE)
foreach (line IN LISTS XML_LINES)
  if (line MATCHES "^ *<TestCase ")
    read_attribute("${line}" name TEST_CASE)
    decode_xml("${TEST_CASE}" TEST_CASE)
  elseif (line MATCHES "^ *<BenchmarkResults ")
    set(IN_BENCHMARK TRUE)
    read_attribute("${line}" name BENCH_NAME)
    read_attribute("${line}" samples BENCH_SAMPLES)
    read_attribute("${line}" iterations BENCH_ITERATIONS)
    decode_xml("${BENCH_NAME}" BENCH_NAME)
    set(BENCH_MEAN "")
    set(BENCH_MEAN_LOW "")
    set(BENCH_MEAN_HIGH "")
    set(BENCH_STD_DEV "")
    set(BENCH_OUTLIER_VARIANCE "")
    set(BENCH_OUTLIERS_LOW_SEVERE "")
    set(BENCH_OUTLIERS_HIGH_SEVERE "")
  elseif (IN_BENCHMARK AND line MATCHES "^ *<failed ")
    message(FATAL_ERROR "benchmark '${BENCH_NAME}' in '${TEST_CASE}' failed")
  elseif (IN_BENCHMARK AND line MATCHES "^ *<mean ")
    read_attribute("${line}" value BENCH_MEAN)
    read_attribute("${line}" lowerBound BENCH_MEAN_LOW)
    read_attribute("${line}" upperBound BENCH_MEAN_HIGH)
  elseif (IN_BENCHMARK AND line MATCHES "^ *<standardDeviation ")
    read_attribute("${line}" value BENCH_STD_DEV)
  elseif (IN_BENCHMARK AND line MATCHES "^ *<outliers ")
    read_attribute("${line}" variance BENCH_OUTLIER_VARIANCE)
    read_attribute("${line}" lowSevere BENCH_OUTLIERS_LOW_SEVERE)
    read_attribute("${line}" highSevere BENCH_OUTLIERS_HIGH_SEVERE)
  elseif (IN_BENCHMARK AND line MATCHES "^ *</BenchmarkResults>")
    set(IN_BENCHMARK FALSE)
    csv_field("${TEST_CASE}" _case)
    csv_field("${BENCH_NAME}" _name)
    string(APPEND CSV_TEXT "2,${_case},${_name},${BENCH_SAMPLES},${BENCH_ITERATIONS},")
    string(APPEND CSV_TEXT "${BENCH_MEAN},${BENCH_MEAN_LOW},${BENCH_MEAN_HIGH},${BENCH_STD_DEV},")
    string(APPEND CSV_TEXT "${BENCH_OUTLIER_VARIANCE},${BENCH_OUTLIERS_LOW_SEVERE},")
    string(APPEND CSV_TEXT "${BENCH_OUTLIERS_HIGH_SEVERE},")
    string(APPEND CSV_TEXT "${HOST_COLUMNS}${NL}")
    math(EXPR ROW_COUNT "${ROW_COUNT} + 1")
  endif ()
endforeach ()

if (ROW_COUNT EQUAL 0)
  message(FATAL_ERROR "no benchmark results in ${XML_FILE} for the filter '${FILTER}'")
endif ()

file(WRITE "${CSV_FILE}" "${CSV_TEXT}")

message(STATUS "csv: ${CSV_FILE}")
message(STATUS "rows: ${ROW_COUNT}")
