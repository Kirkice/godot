cmake_minimum_required(VERSION 3.21)
get_filename_component(bin "${server}" DIRECTORY)
file(GLOB cuda_kernels "${cuda}/kernel_sm_*.cubin.zst" "${cuda}/kernel_compute_*.ptx.zst")
if(NOT cuda_kernels)
  message(FATAL_ERROR "No CUDA kernels built; check nvcc and CYCLES_CUDA_BINARIES_ARCH")
endif()
file(MAKE_DIRECTORY "${bin}/lib")
foreach(kernel IN ITEMS ${cuda_kernels} "${optix}/kernel_optix.ptx.zst"
        "${optix}/kernel_optix_mnee.ptx.zst" "${optix}/kernel_optix_shader_raytrace.ptx.zst")
  get_filename_component(name "${kernel}" NAME)
  file(COPY_FILE "${kernel}" "${bin}/lib/${name}" ONLY_IF_DIFFERENT)
endforeach()

# Standalone Cycles does not run Blender's application DLL installer. Include
# the dynamically loaded OIDN backends as roots of the import graph too.
file(GLOB dirs LIST_DIRECTORIES true "${libdir}/*/bin" "${libdir}/*/lib")
file(GLOB plugins "${libdir}/OpenImageDenoise/bin/OpenImageDenoise_device_cpu.dll"
                  "${libdir}/OpenImageDenoise/bin/OpenImageDenoise_device_cuda.dll")
set(modules)
foreach(plugin IN LISTS plugins)
  get_filename_component(name "${plugin}" NAME)
  file(COPY_FILE "${plugin}" "${bin}/${name}" ONLY_IF_DIFFERENT)
  list(APPEND modules "${bin}/${name}")
endforeach()
set(CMAKE_GET_RUNTIME_DEPENDENCIES_PLATFORM windows+pe)
set(CMAKE_GET_RUNTIME_DEPENDENCIES_TOOL dumpbin)
find_program(CMAKE_GET_RUNTIME_DEPENDENCIES_COMMAND dumpbin REQUIRED)
file(GET_RUNTIME_DEPENDENCIES
  EXECUTABLES "${server}"
  MODULES ${modules}
  DIRECTORIES ${dirs}
  PRE_EXCLUDE_REGEXES "^api-ms-" "^ext-ms-"
  POST_EXCLUDE_REGEXES "[/\\\\][Ss]ystem32[/\\\\]"
  RESOLVED_DEPENDENCIES_VAR dependencies)
foreach(dll IN LISTS dependencies)
  # Resolve against the checkout even when a previous build has staged an
  # older DLL next to the executable. Never redistribute system/driver DLLs.
  get_filename_component(name "${dll}" NAME)
  find_file(source "${name}" PATHS ${dirs} NO_DEFAULT_PATH NO_CACHE REQUIRED)
  file(COPY_FILE "${source}" "${bin}/${name}" ONLY_IF_DIFFERENT)
  unset(source)
endforeach()
