@echo off
setlocal

echo ======================================================================
echo   Building HOI4 CPU ^& Thread Optimizer v2.0.0 (version.dll)
echo ======================================================================

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo [ERROR] Visual Studio Installer / vswhere.exe not found!
    echo Please install Visual Studio 2022/2026 with "Desktop development with C++".
    pause
    exit /b 1
)

set "HOI4_VSDIR="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
    set "HOI4_VSDIR=%%i"
)

if not defined HOI4_VSDIR (
    echo [ERROR] No Visual Studio installation with MSVC x64 tools found!
    pause
    exit /b 1
)

if not exist "%HOI4_VSDIR%\VC\Auxiliary\Build\vcvarsall.bat" (
    echo [ERROR] vcvarsall.bat not found in: %HOI4_VSDIR%
    pause
    exit /b 1
)

echo [+] Initializing MSVC x64 build environment...
call "%HOI4_VSDIR%\VC\Auxiliary\Build\vcvarsall.bat" x64
if %ERRORLEVEL% neq 0 (
    echo [ERROR] Failed to initialize MSVC environment.
    pause
    exit /b %ERRORLEVEL%
)

cd /d "%~dp0"
if not exist "bin" mkdir "bin"

echo [+] Compiling src\hoi4_optimizer.cpp...
cl /nologo /LD /O2 /MT /EHsc /W3 /Fe:bin\version.dll src\hoi4_optimizer.cpp
set "BUILD_RC=%ERRORLEVEL%"

if %BUILD_RC% equ 0 (
    echo.
    echo ======================================================================
    echo [SUCCESS] Successfully built bin\version.dll!
    echo ======================================================================
    del /f /q bin\version.lib bin\version.exp hoi4_optimizer.obj 2>nul
) else (
    echo.
    echo [FAILED] Compilation failed with error code %BUILD_RC%.
    exit /b %BUILD_RC%
)

endlocal
