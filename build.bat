@echo off
rem Builds build\release\codebase-memory-mcp.exe with the clang shipped in Visual Studio. Usage: build.bat [ninja arguments]
setlocal
set "VSW=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSW%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Llvm.Clang -property installationPath`) do set "VS=%%i"
if not defined VS (echo Visual Studio with the "C++ Clang tools" component was not found. & exit /b 1)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul || exit /b 1
set "PATH=%VS%\VC\Tools\Llvm\x64\bin;%PATH%"
cd /d "%~dp0"
if not exist build\release\build.ninja cmake --preset release || exit /b 1
cmake --build --preset release -- %*
