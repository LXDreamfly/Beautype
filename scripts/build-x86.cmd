@echo off
setlocal

cd /d %~dp0..

if "%VCVARS%"=="" set VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat
if "%CMAKE_EXE%"=="" set CMAKE_EXE=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe

call "%VCVARS%" >nul 2>&1
if errorlevel 1 ( echo [ERR] vcvars32 failed - check VCVARS & exit /b 1 )

if "%VCPKG_INSTALLED_DIR%"=="" (
  if "%VCPKG_ROOT%"=="" (
    echo [ERR] 请设置 VCPKG_ROOT（vcpkg 根目录）或 VCPKG_INSTALLED_DIR（installed 目录）
    exit /b 1
  )
  set VCPKG_INSTALLED_DIR=%VCPKG_ROOT%\installed
)
if "%BOOST_STAGE_LIB%"=="" (
  if "%BOOST_ROOT%"=="" (
    echo [ERR] 请设置 BOOST_ROOT（Boost 根目录）或 BOOST_STAGE_LIB（32 位 b2 库目录）
    exit /b 1
  )
  set BOOST_STAGE_LIB=%BOOST_ROOT%\stage-x86\lib
)
set TRIPLET=x86-windows-static

echo [1/2] configure build-x86 (Win32, TSF only)...
"%CMAKE_EXE%" -S . -B build-x86 -A Win32 ^
  -DRIME_BEAUTIFY_BUILD_TSF_X86=ON ^
  -DVCPKG_INSTALLED_DIR=%VCPKG_INSTALLED_DIR% ^
  -DVCPKG_TARGET_TRIPLET=%TRIPLET% ^
  -DCMAKE_PREFIX_PATH=%VCPKG_INSTALLED_DIR%/%TRIPLET% ^
  -DGlog_INCLUDE_PATH=%VCPKG_INSTALLED_DIR%/%TRIPLET%/include ^
  -DGflags_INCLUDE_PATH=%VCPKG_INSTALLED_DIR%/%TRIPLET%/include ^
  -DBEAUTYPE_BOOST_STAGE_LIB=%BOOST_STAGE_LIB%
if errorlevel 1 ( echo [ERR] configure failed & exit /b 1 )

echo [2/2] build targets rime_tsf register_tip...
"%CMAKE_EXE%" --build build-x86 --config Release --target rime_tsf register_tip --parallel
if errorlevel 1 ( echo [ERR] build failed & exit /b 1 )

echo [OK] x86 build done. Copy build-x86\src\ime\Release\rime_tsf.dll to packaging\Beautype\x86\ before packaging.
endlocal
