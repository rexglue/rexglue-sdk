# Writes the assembly manifest of a library folder on Windows. Run with cmake -DFOLDER=<folder> -P.
# The assembly has the name of the folder and holds every DLL in it.
cmake_minimum_required(VERSION 3.30)

get_filename_component(folder_name "${FOLDER}" NAME)
file(
  GLOB dlls
  RELATIVE "${FOLDER}"
  "${FOLDER}/*.dll"
)
string(TOLOWER "${folder_name}.dll" name_dll)
set(FILES "")
foreach (dll IN LISTS dlls)
  string(TOLOWER "${dll}" dll_lower)
  if (dll_lower STREQUAL name_dll)
    message(
      FATAL_ERROR "The library folder '${folder_name}' has the name of the library '${dll}' in it, "
                  "and Windows then does not read its manifest. Give the folder another name"
    )
  endif ()
  string(APPEND FILES "  <file name=\"${dll}\"/>\n")
endforeach ()
file(
  WRITE "${FOLDER}/${folder_name}.manifest"
  "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>
<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">
  <assemblyIdentity type=\"win32\" name=\"${folder_name}\" version=\"1.0.0.0\"/>
${FILES}</assembly>
"
)
