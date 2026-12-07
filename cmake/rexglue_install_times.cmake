# Install steps that give a file the time of the install when its content changes.
#
# file(INSTALL) gives each installed file the time of its source. A header edited before a project
# built against the previous install, and installed after, keeps a time older than the project's
# objects, so the project does not compile it again. The same holds for a library that a project
# links and for the files of the package that its configure reads.
#
# rexglue_install_times_begin runs before the rules that install the entries and
# rexglue_install_times_end after them. The entries are paths below the install prefix.
#   REPLACE  folders whose installed files that the install no longer writes are removed
#   KEEP     folders or files whose installed files that the install does not write stay
#
# begin moves each existing entry to a folder or file with the suffix .rexold, which keeps its file
# times. end puts back each file of that copy whose content equals the new file, so it keeps its
# time. A new file and a file with other content get the time of the install.

# rexglue_install_try_move(<from> <to> <out_var>) sets out_var to an empty string, or to the error.
function (rexglue_install_try_move from to out_var)
  file(RENAME "${from}" "${to}" RESULT _result)
  if (_result)
    set(${out_var}
        "${_result}"
        PARENT_SCOPE
    )
  else ()
    set(${out_var}
        ""
        PARENT_SCOPE
    )
  endif ()
endfunction ()

# rexglue_install_move(<from> <to>) stops the install when the move fails.
function (rexglue_install_move from to)
  rexglue_install_try_move("${from}" "${to}" _error)
  if (_error)
    message(FATAL_ERROR "The install cannot move ${from} to ${to}: ${_error}")
  endif ()
endfunction ()

# rexglue_install_hold(<root> <entry>...) moves each existing entry below root to <entry>.rexold.
# When a move fails, the entries it moved go back and the install stops.
function (rexglue_install_hold root)
  set(_entries ${ARGN})
  list(REMOVE_DUPLICATES _entries)
  set(_moved "")
  foreach (_entry IN LISTS _entries)
    set(_path "${root}/${_entry}")
    set(_old "${_path}.rexold")
    if (EXISTS "${_old}")
      # An earlier install stopped before it finished. Its copy holds the times of the last
      # complete install.
      file(REMOVE_RECURSE "${_path}")
    elseif (EXISTS "${_path}")
      rexglue_install_try_move("${_path}" "${_old}" _error)
      if (_error)
        foreach (_done IN LISTS _moved)
          file(RENAME "${root}/${_done}.rexold" "${root}/${_done}")
        endforeach ()
        message(
          FATAL_ERROR
            "The install cannot move ${_path} to ${_old}. A program that holds a file in it open "
            "blocks the move. Close that program and install again. (${_error})"
        )
      endif ()
      list(APPEND _moved "${_entry}")
    endif ()
  endforeach ()
endfunction ()

# rexglue_install_same_content(<first> <second> <out_var>) sets out_var to TRUE for equal content.
function (rexglue_install_same_content first second out_var)
  set(${out_var}
      FALSE
      PARENT_SCOPE
  )
  file(SIZE "${first}" _first_size)
  file(SIZE "${second}" _second_size)
  if (NOT _first_size EQUAL _second_size)
    return()
  endif ()
  file(SHA256 "${first}" _first_hash)
  file(SHA256 "${second}" _second_hash)
  if (_first_hash STREQUAL _second_hash)
    set(${out_var}
        TRUE
        PARENT_SCOPE
    )
  endif ()
endfunction ()

# rexglue_install_settle_file(<path> <old> <keep_stale>) puts the old copy of a file back when the
# content is the same, and gives any other written file the time of the install.
function (rexglue_install_settle_file path old keep_stale)
  if (EXISTS "${path}")
    set(_same FALSE)
    if (EXISTS "${old}")
      rexglue_install_same_content("${path}" "${old}" _same)
    endif ()
    if (_same)
      file(REMOVE "${path}")
      rexglue_install_move("${old}" "${path}")
    else ()
      file(TOUCH_NOCREATE "${path}")
    endif ()
  elseif (keep_stale AND EXISTS "${old}")
    rexglue_install_move("${old}" "${path}")
  endif ()
endfunction ()

# rexglue_install_settle_folder(<path> <old> <keep_stale>) does the same for each file of a folder.
# A file only the old copy holds comes back when keep_stale is true.
function (rexglue_install_settle_folder path old keep_stale)
  file(
    GLOB_RECURSE _written
    LIST_DIRECTORIES false
    RELATIVE "${path}"
    "${path}/*"
  )
  foreach (_relative IN LISTS _written)
    set(_same FALSE)
    if (EXISTS "${old}/${_relative}")
      rexglue_install_same_content("${path}/${_relative}" "${old}/${_relative}" _same)
    endif ()
    if (_same)
      file(REMOVE "${path}/${_relative}")
      rexglue_install_move("${old}/${_relative}" "${path}/${_relative}")
    else ()
      file(TOUCH_NOCREATE "${path}/${_relative}")
      file(REMOVE "${old}/${_relative}")
    endif ()
  endforeach ()
  if (keep_stale AND EXISTS "${old}")
    file(
      GLOB_RECURSE _stale
      LIST_DIRECTORIES false
      RELATIVE "${old}"
      "${old}/*"
    )
    foreach (_relative IN LISTS _stale)
      get_filename_component(_folder "${path}/${_relative}" DIRECTORY)
      file(MAKE_DIRECTORY "${_folder}")
      rexglue_install_move("${old}/${_relative}" "${path}/${_relative}")
    endforeach ()
  endif ()
endfunction ()

# rexglue_install_settle(<root> [REPLACE <entry>...] [KEEP <entry>...]) settles every entry.
function (rexglue_install_settle root)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "" "" "REPLACE;KEEP")
  set(_replace ${ARG_REPLACE})
  set(_keep ${ARG_KEEP})
  list(REMOVE_DUPLICATES _replace)
  list(REMOVE_DUPLICATES _keep)
  foreach (_mode IN ITEMS REPLACE KEEP)
    if (_mode STREQUAL "KEEP")
      set(_entries ${_keep})
      set(_keep_stale TRUE)
    else ()
      set(_entries ${_replace})
      set(_keep_stale FALSE)
    endif ()
    foreach (_entry IN LISTS _entries)
      set(_path "${root}/${_entry}")
      set(_old "${_path}.rexold")
      if (IS_DIRECTORY "${_path}" OR IS_DIRECTORY "${_old}")
        if (EXISTS "${_path}" OR _keep_stale)
          file(MAKE_DIRECTORY "${_path}")
          rexglue_install_settle_folder("${_path}" "${_old}" ${_keep_stale})
        endif ()
      else ()
        rexglue_install_settle_file("${_path}" "${_old}" ${_keep_stale})
      endif ()
      file(REMOVE_RECURSE "${_old}")
    endforeach ()
  endforeach ()
endfunction ()

# Adds the install rule that runs rexglue_install_hold. Takes REPLACE and KEEP as the settle step
# does.
function (rexglue_install_times_begin)
  cmake_parse_arguments(PARSE_ARGV 0 ARG "" "" "REPLACE;KEEP")
  install(
    CODE "
    include(\"${CMAKE_CURRENT_FUNCTION_LIST_FILE}\")
    rexglue_install_hold(\"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}\" ${ARG_REPLACE} ${ARG_KEEP})
    "
  )
endfunction ()

# Adds the install rule that runs rexglue_install_settle.
function (rexglue_install_times_end)
  cmake_parse_arguments(PARSE_ARGV 0 ARG "" "" "REPLACE;KEEP")
  install(
    CODE "
    include(\"${CMAKE_CURRENT_FUNCTION_LIST_FILE}\")
    rexglue_install_settle(\"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}\"
      REPLACE ${ARG_REPLACE} KEEP ${ARG_KEEP})
    "
  )
endfunction ()
