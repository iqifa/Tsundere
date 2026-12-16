@echo off
setlocal
cd /d "%~dp0.."
if "%~1"=="" (
    echo Usage: %~nx0 path-to-sponza.obj [--model-preview or --capture-views or --single-bounce or --lightcuts or --budget-sweep or --resolution-sweep or --convergence]
    exit /b 1
)
if not defined VULKAN_SDK set "VULKAN_SDK=C:\VulkanSDK\1.4.357.0"
if not exist bin\T_Core.lib (
    echo Build the Vulkan Debug configuration first.
    exit /b 1
)
where cl >nul 2>&1
if errorlevel 1 (
    echo Run this script from an x64 Visual Studio Developer Command Prompt.
    exit /b 1
)
set "TS_SURFEL_ASSIMP="
for %%f in (Dependence\lib\assimp\assimp-vc*-mtd.lib) do set "TS_SURFEL_ASSIMP=%%f"
if not defined TS_SURFEL_ASSIMP (
    echo Assimp Debug import library not found.
    exit /b 1
)
if not exist build\surfel-gi-tests mkdir build\surfel-gi-tests
cl /nologo /utf-8 /std:c++17 /EHsc /MDd /DT_PLATFORM_WINDOWS /DVulkan_For_Render /DENABLE_PT_DIRTY_VALIDATION=1 /D"IMGUI_API=__declspec(dllimport)" /I T_Core/src /I T_Core/vender /I T_Tool/include /I T_UI/include /I Dependence/include /I "%VULKAN_SDK%/Include" tests/VulkanSurfelGISponza.cpp /Fo:build/surfel-gi-tests/ /Fe:bin/VulkanSurfelGISponza.exe /link bin/T_Core.lib "%TS_SURFEL_ASSIMP%" /LIBPATH:"%VULKAN_SDK%/Lib" vulkan-1.lib user32.lib gdi32.lib shell32.lib
if errorlevel 1 exit /b 1
bin\VulkanSurfelGISponza.exe "%~1" %2
exit /b %errorlevel%
