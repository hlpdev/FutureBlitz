# Programs link the runtime and std's bundled libraries, whose asserts and logs name their source
# files with __FILE__: by their paths from the checkout or the build folder, so no program has the
# folder fb was built in. Of two options that fit a path, the last is used. Debug info keeps the
# whole paths, which a debugger finds the files by, and a release of fb has none.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  foreach(fb_folder IN ITEMS "${PROJECT_SOURCE_DIR}" "${PROJECT_BINARY_DIR}"
                             "${PROJECT_BINARY_DIR}/_deps")
    file(TO_NATIVE_PATH "${fb_folder}/" fb_native_folder)
    set(fb_spellings "${fb_folder}/" "${fb_native_folder}")
    list(REMOVE_DUPLICATES fb_spellings)
    foreach(fb_spelling IN LISTS fb_spellings)
      add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-fmacro-prefix-map=${fb_spelling}=>")
    endforeach()
  endforeach()
endif()
