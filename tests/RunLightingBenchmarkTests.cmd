@echo off
setlocal
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSROOT=%%i"
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" || exit /b 1
if not defined VULKAN_SDK set "VULKAN_SDK=C:\VulkanSDK\1.4.357.0"
cl /nologo /std:c++17 /EHsc /utf-8 /MDd /DT_PLATFORM_WINDOWS "/DIMGUI_API=__declspec(dllimport)" /I T_Core/vender /I T_Core/src /I T_Core/src/Core /I T_Core/src/Platform/GL /I T_Tool/include /I T_UI/include /I Dependence/include /I "%VULKAN_SDK%/Include" /DOpenGL_For_Render /Fo:bin/ /Fe:bin/LightingBenchmarkTests.exe tests/LightingBenchmarkTests.cpp /link /LIBPATH:bin T_Core.lib /LIBPATH:Dependence/lib/GLEW glew32.lib opengl32.lib /LIBPATH:Dependence/lib/GLFW glfw3.lib user32.lib gdi32.lib shell32.lib
if errorlevel 1 exit /b 1
bin\LightingBenchmarkTests.exe
exit /b %errorlevel%
