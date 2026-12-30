# Run in an x64 Visual Studio developer shell with Blender's windows_x64
# libraries, Ninja, CUDA Toolkit and the OptiX SDK installed.
$ErrorActionPreference = 'Stop'
$blender = if ($env:BLENDER_SOURCE) { $env:BLENDER_SOURCE } else { "$PSScriptRoot\..\..\blender" }
$build = if ($env:BUILD_DIR) { $env:BUILD_DIR } else { "$PSScriptRoot\..\..\build_cycles_release" }
$jobs = if ($env:JOBS) { $env:JOBS } else { 8 }
if (!$env:OPTIX_ROOT_DIR -or !(Test-Path "$env:OPTIX_ROOT_DIR\include\optix.h")) {
    throw 'Set OPTIX_ROOT_DIR to the OptiX SDK root (8.0 or newer).'
}
$includes = "$PSScriptRoot/cmake/server.cmake".Replace('\', '/')
$options = @(
    "-DCMAKE_PROJECT_Blender_INCLUDE=$includes"
    '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON'
    '-DCMAKE_BUILD_TYPE=Release'
    "-DCMAKE_INSTALL_PREFIX=$build/bin"
    '-DWITH_BLENDER=OFF', '-DWITH_CYCLES=ON', '-DWITH_CYCLES_BLENDER=OFF'
    '-DWITH_CYCLES_STANDALONE=ON', '-DWITH_CYCLES_STANDALONE_GUI=OFF'
    '-DWITH_CYCLES_DEVICE_CUDA=ON', '-DWITH_CUDA_DYNLOAD=ON'
    '-DWITH_CYCLES_DEVICE_OPTIX=ON', "-DOPTIX_ROOT_DIR=$env:OPTIX_ROOT_DIR"
    '-DWITH_CYCLES_CUDA_BINARIES=ON', '-DWITH_CYCLES_CUDA_BUILD_SERIAL=ON'
    '-DWITH_CYCLES_DEVICE_HIP=OFF', '-DWITH_CYCLES_DEVICE_ONEAPI=OFF'
    '-DWITH_EMBREE=ON', '-DWITH_OPENIMAGEDENOISE=ON', '-DWITH_CYCLES_PATH_GUIDING=ON'
    '-DWITH_CYCLES_OSL=OFF', '-DWITH_USD=OFF', '-DWITH_PYTHON=OFF'
)
cmake -S $blender -B $build -G Ninja @options
if ($LASTEXITCODE) { exit $LASTEXITCODE }
cmake --build $build --target gcrs-windows --parallel $jobs
exit $LASTEXITCODE
