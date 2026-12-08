@echo off
setlocal
cd /d "%~dp0"

where cl.exe >nul 2>&1
if errorlevel 1 (
    if exist "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
    ) else if exist "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
    ) else if exist "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat" >nul
    ) else if exist "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul
    ) else (
        echo Could not find Visual Studio 2022 vcvars64.bat.
        exit /b 1
    )
)

set MH=third_party\minhook
cl.exe /nologo /c /O2 /MT /W3 /I"%MH%\include" ^
    "%MH%\src\buffer.c" ^
    "%MH%\src\hook.c" ^
    "%MH%\src\trampoline.c" ^
    "%MH%\src\hde\hde64.c"
if errorlevel 1 exit /b 1

cl.exe /nologo /LD /O2 /EHa /std:c++20 /W4 /WX /MT ^
    /I"include\imgui" ^
    /I"include\reshade" ^
    /I"%MH%\include" ^
    rt_ultra_addon.cpp ^
    buffer.obj hook.obj trampoline.obj hde64.obj ^
    /Fe:larp-rt-ultra.addon64 ^
    /link psapi.lib
set RC=%errorlevel%

del /q buffer.obj hook.obj trampoline.obj hde64.obj rt_ultra_addon.obj larp-rt-ultra.exp larp-rt-ultra.lib 2>nul
exit /b %RC%
