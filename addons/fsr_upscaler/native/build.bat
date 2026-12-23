@echo off
rem Builds bin\fsr_upscaler.dll. Needs Visual Studio 2022 (C++ workload) and the
rem Vulkan headers (any 1.4 release, e.g. thirdparty\vulkan\include of the Godot
rem source or github.com/KhronosGroup/Vulkan-Headers):
rem   native\build.bat C:\path\to\vulkan\include
setlocal
if "%~1"=="" (
	echo usage: build.bat VULKAN_INCLUDE_FOLDER
	exit /b 2
)
set INC=%~f1
set VS=
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do set VS=%%i
if "%VS%"=="" (
	echo Visual Studio not found
	exit /b 1
)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
set OUT=%TEMP%\fsr_upscaler_build
if not exist "%OUT%" mkdir "%OUT%"
cd /d "%OUT%"
cl /nologo /std:c++17 /O2 /MT /W3 /EHs-c- /GR- /LD /I "%INC%" "%~dp0fsr_upscaler.cpp" /Fe:fsr_upscaler.dll /link /OPT:REF /OPT:ICF /INCREMENTAL:NO /Brepro
if errorlevel 1 exit /b 1
copy /y fsr_upscaler.dll "%~dp0..\bin\fsr_upscaler.dll" >nul
copy /y "%~dp0fsr_upscaler_layer.json" "%~dp0..\bin\fsr_upscaler_layer.json" >nul
certutil -hashfile "%~dp0..\bin\fsr_upscaler.dll" SHA256
