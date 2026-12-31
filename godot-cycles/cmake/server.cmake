# Blender uses CMAKE_SOURCE_DIR throughout. Add our target after its own targets
# are defined, rather than embedding Blender or editing its source checkout.
function(gcrs_add_server)
  if(NOT TARGET cycles OR WITH_BLENDER)
    message(FATAL_ERROR "GCRS requires standalone Cycles")
  endif()
  # Blender 5.4's standalone build adds guardedalloc without its profile dependency.
  if(TARGET bf_intern_guardedalloc AND NOT TARGET bf::intern::profile)
    # DEFER cannot add a subdirectory. Expose Blender's header-only target directly.
    add_library(bf::intern::profile INTERFACE IMPORTED GLOBAL)
    target_include_directories(bf::intern::profile INTERFACE "${CMAKE_SOURCE_DIR}/intern/profile")
    target_link_libraries(bf::intern::profile INTERFACE bf::dependencies::optional::tracy_client)
  endif()
  if(WIN32)
    if(NOT WITH_CYCLES_DEVICE_CUDA OR NOT TARGET cycles_kernel_cuda OR NOT TARGET cycles_kernel_optix)
      message(FATAL_ERROR "GCRS requires the CUDA toolkit and OptiX SDK with precompiled kernels")
    endif()
  elseif(NOT APPLE OR NOT WITH_CYCLES_DEVICE_METAL)
    message(FATAL_ERROR "GCRS requires macOS with Metal or Windows with CUDA and OptiX")
  endif()
  set(core "${CMAKE_SOURCE_DIR}/intern/cycles")
  set(server "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../server")
  add_executable(godot-cycles-server "${server}/main.cpp" "${server}/service.cpp"
                 "${server}/scene_sync.cpp" "${server}/shaders.cpp" "${server}/lightmap.cpp"
                 "${server}/probes.cpp")
  # Cycles sets ABI-affecting macros with directory-scoped add_definitions().
  get_directory_property(definitions DIRECTORY "${core}/app" COMPILE_DEFINITIONS)
  target_compile_definitions(godot-cycles-server PRIVATE ${definitions})
  foreach(prop IN ITEMS INCLUDE_DIRECTORIES COMPILE_OPTIONS LINK_LIBRARIES)
    get_target_property(settings cycles ${prop})
    if(settings)
      set_property(TARGET godot-cycles-server PROPERTY ${prop} "${settings}")
    endif()
  endforeach()
  set_target_properties(godot-cycles-server PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  if(WIN32)
    # Kernel updates do not relink the executable. Stage them on every build.
    add_custom_target(gcrs-windows
      COMMAND "${CMAKE_COMMAND}"
        "-Dserver=$<TARGET_FILE:godot-cycles-server>"
        "-Dlibdir=${LIBDIR}"
        "-Dcuda=$<TARGET_PROPERTY:cycles_kernel_cuda,BINARY_DIR>"
        "-Doptix=$<TARGET_PROPERTY:cycles_kernel_optix,BINARY_DIR>"
        -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/stage_windows.cmake"
      DEPENDS godot-cycles-server cycles_kernel_cuda cycles_kernel_optix
      VERBATIM)
  else()
    target_link_libraries(godot-cycles-server PRIVATE "-framework Metal")
    # Metal resolves source/kernel and source/util relative to the executable.
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    file(CREATE_LINK "${core}" "${CMAKE_BINARY_DIR}/bin/source" SYMBOLIC)
  endif()
endfunction()
cmake_language(DEFER CALL gcrs_add_server)
