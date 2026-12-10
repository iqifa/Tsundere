@echo off
setlocal
rem Run at the repository root from an x64 developer prompt after building the OpenGL T_Core.
if not exist build mkdir build
cl /utf-8 /nologo /std:c++17 /EHsc /MDd /Z7 /DT_PLATFORM_WINDOWS /DOpenGL_For_Render /I T_Core/src /I T_Core/src/Core /I T_Core/vender /I Dependence/include /I T_Tool/include /I T_UI/include /I "%VULKAN_SDK%/Include" tests/LightmapTests.cpp /Fo:build/LightmapTests.obj /Fe:bin/LightmapTests.exe /link /LIBPATH:bin /LIBPATH:Dependence/lib/GLEW /LIBPATH:Dependence/lib/GLFW T_Core.lib glew32.lib glfw3.lib opengl32.lib user32.lib gdi32.lib shell32.lib
if errorlevel 1 exit /b 1
bin\LightmapTests.exe
