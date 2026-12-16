@echo off
setlocal

cd /d %~dp0..

if "%VCVARS%"=="" set VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat
if "%CMAKE_EXE%"=="" set CMAKE_EXE=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe

call "%VCVARS%" >nul 2>&1
if errorlevel 1 ( echo [ERR] vcvars64 failed - check VCVARS & exit /b 1 )

if "%LIBRIME_SOURCE_DIR%"=="" (
  if exist third_party\librime\CMakeLists.txt (
    set LIBRIME_SOURCE_DIR=%CD%\third_party\librime
  ) else (
    echo [ERR] 未找到 librime 源码：请先运行 scripts\get-librime.cmd，或设置 LIBRIME_SOURCE_DIR
    exit /b 1
  )
)
if "%VCPKG_INSTALLED_DIR%"=="" (
  if "%VCPKG_ROOT%"=="" (
    echo [ERR] 请设置 VCPKG_ROOT（vcpkg 根目录）或 VCPKG_INSTALLED_DIR（installed 目录）
    exit /b 1
  )
  set VCPKG_INSTALLED_DIR=%VCPKG_ROOT%\installed
)
set TRIPLET=x64-windows-static

echo [1/2] configure build (x64)...
"%CMAKE_EXE%" -S . -B build ^
  -DRIME_BEAUTIFY_BUILD_TESTS=ON ^
  -DLIBRIME_SOURCE_DIR=%LIBRIME_SOURCE_DIR% ^
  -DVCPKG_INSTALLED_DIR=%VCPKG_INSTALLED_DIR% ^
  -DVCPKG_TARGET_TRIPLET=%TRIPLET% ^
  -DCMAKE_PREFIX_PATH=%VCPKG_INSTALLED_DIR%/%TRIPLET% ^
  -DGlog_INCLUDE_PATH=%VCPKG_INSTALLED_DIR%/%TRIPLET%/include ^
  -DGflags_INCLUDE_PATH=%VCPKG_INSTALLED_DIR%/%TRIPLET%/include
if errorlevel 1 ( echo [ERR] configure failed & exit /b 1 )

echo [2/2] build targets rime_server rime_tsf register_tip deployer...
"%CMAKE_EXE%" --build build --config Release --target rime_server rime_tsf register_tip deployer --parallel
if errorlevel 1 ( echo [ERR] build failed & exit /b 1 )

echo [OK] x64 build done.
endlocal
