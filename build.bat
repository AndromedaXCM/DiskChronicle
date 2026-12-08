@echo off
setlocal enabledelayedexpansion
cd /d "%~dp0"

set "NO_PAUSE=0"
set "EMBED_MISANS=0"
set "RUN_TEST=0"
set "FORCE_REBUILD=0"

:parse_args
if "%~1"=="" goto :args_done
if /i "%~1"=="--nopause" set "NO_PAUSE=1"
if /i "%~1"=="--embed-misans" set "EMBED_MISANS=1"
if /i "%~1"=="test" set "RUN_TEST=1"
if /i "%~1"=="--test" set "RUN_TEST=1"
if /i "%~1"=="rebuild" set "FORCE_REBUILD=1"
if /i "%~1"=="--rebuild" set "FORCE_REBUILD=1"
shift
goto :parse_args
:args_done

where g++ >nul 2>nul
if errorlevel 1 (
    if exist "C:\msys64\ucrt64\bin\g++.exe" (
        set "PATH=C:\msys64\ucrt64\bin;%PATH%"
    )
)

set "OBJ_DIR=build_obj"
if not exist "%OBJ_DIR%" mkdir "%OBJ_DIR%"

set "STAMP_FILE=%OBJ_DIR%\gc_sections_v2.stamp"
if not exist "%STAMP_FILE%" set "FORCE_REBUILD=1"
if "%FORCE_REBUILD%"=="1" (
    del /q "%OBJ_DIR%\*.o" >nul 2>nul
)

set "INC=-Isrc -Ithird_party\imgui -Ithird_party\imgui\backends -Ithird_party\implot"
set "CXX=g++"
set "COMMON_FLAGS=-std=c++17 -O2 -ffunction-sections -fdata-sections -DUNICODE -D_UNICODE"

if "%RUN_TEST%"=="1" goto :build_and_run_tests

echo [1/4] Compiling third_party (Dear ImGui + ImPlot)...
for %%F in (
    third_party\imgui\imgui.cpp
    third_party\imgui\imgui_draw.cpp
    third_party\imgui\imgui_tables.cpp
    third_party\imgui\imgui_widgets.cpp
    third_party\imgui\backends\imgui_impl_win32.cpp
    third_party\imgui\backends\imgui_impl_dx11.cpp
    third_party\implot\implot.cpp
    third_party\implot\implot_items.cpp
) do (
    set "BASE=%%~nF"
    set "OBJ=%OBJ_DIR%\!BASE!.o"
    if not exist "!OBJ!" (
        echo   CC %%F
        %CXX% %COMMON_FLAGS% %INC% -c "%%F" -o "!OBJ!"
        if errorlevel 1 goto :fail
    )
)
> "%STAMP_FILE%" echo ok

echo [2/4] Font resource step...
set "FONT_RES_OBJ="
if "%EMBED_MISANS%"=="1" (
    set "FONT_SRC="
    if exist "fonts\MiSans-Regular.ttf" set "FONT_SRC=fonts\MiSans-Regular.ttf"
    if not defined FONT_SRC if exist "C:\Windows\Fonts\MiSans-Regular.ttf" set "FONT_SRC=C:\Windows\Fonts\MiSans-Regular.ttf"
    if not defined FONT_SRC if exist "%LOCALAPPDATA%\Microsoft\Windows\Fonts\MiSans-Regular.ttf" set "FONT_SRC=%LOCALAPPDATA%\Microsoft\Windows\Fonts\MiSans-Regular.ttf"
    if defined FONT_SRC (
        echo   Embedding unmodified MiSans font from: !FONT_SRC!
        set "FONT_RC_PATH=!FONT_SRC:\=\\!"
        > "%OBJ_DIR%\font_res.rc" echo 101 RCDATA "!FONT_RC_PATH!"
        windres "%OBJ_DIR%\font_res.rc" -O coff -o "%OBJ_DIR%\font_res.o"
        if errorlevel 1 goto :fail
        set "FONT_RES_OBJ=%OBJ_DIR%\font_res.o"
    ) else (
        echo   [WARN] --embed-misans specified, but MiSans-Regular.ttf was not found locally.
    )
) else (
    echo   [INFO] Default build skips embedding raw font binary ^(pass --embed-misans to embed^).
)

echo [3/4] Compiling core and GUI (src)...
for %%F in (
    src\disk_analyzer.cpp
    src\disk_scanner.cpp
    src\history_store.cpp
    src\gui_app.cpp
    src\main.cpp
) do (
    set "BASE=%%~nF"
    set "OBJ=%OBJ_DIR%\!BASE!.o"
    echo   CC %%F
    %CXX% %COMMON_FLAGS% -Wall -Wextra %INC% -c "%%F" -o "!OBJ!"
    if errorlevel 1 goto :fail
)

echo [4/4] Linking DiskChronicle.exe...
%CXX% -mwindows -municode -static -static-libgcc -static-libstdc++ -Wl,--gc-sections ^
    "%OBJ_DIR%\imgui.o" ^
    "%OBJ_DIR%\imgui_draw.o" ^
    "%OBJ_DIR%\imgui_tables.o" ^
    "%OBJ_DIR%\imgui_widgets.o" ^
    "%OBJ_DIR%\imgui_impl_win32.o" ^
    "%OBJ_DIR%\imgui_impl_dx11.o" ^
    "%OBJ_DIR%\implot.o" ^
    "%OBJ_DIR%\implot_items.o" ^
    "%OBJ_DIR%\disk_analyzer.o" ^
    "%OBJ_DIR%\disk_scanner.o" ^
    "%OBJ_DIR%\history_store.o" ^
    "%OBJ_DIR%\gui_app.o" ^
    "%OBJ_DIR%\main.o" ^
    %FONT_RES_OBJ% ^
    -lsqlite3 -lz ^
    -ld3d11 -ldxgi -ld3dcompiler -ldwmapi -lsetupapi -lcfgmgr32 -lole32 -loleaut32 -lwbemuuid -lshell32 -lgdi32 -luuid ^
    -o DiskChronicle.exe
if errorlevel 1 goto :fail

strip -s DiskChronicle.exe
echo [OK] Build succeeded: DiskChronicle.exe
if "%NO_PAUSE%"=="0" pause
exit /b 0

:build_and_run_tests
echo [1/2] Compiling core unit tests...
for %%F in (
    src\disk_analyzer.cpp
    src\disk_scanner.cpp
    src\history_store.cpp
    tests\test_core.cpp
) do (
    set "BASE=%%~nF"
    set "OBJ=%OBJ_DIR%\!BASE!.o"
    echo   CC %%F
    %CXX% %COMMON_FLAGS% -Wall -Wextra -Isrc -c "%%F" -o "!OBJ!"
    if errorlevel 1 goto :fail
)
%CXX% -static -static-libgcc -static-libstdc++ -Wl,--gc-sections ^
    "%OBJ_DIR%\disk_analyzer.o" ^
    "%OBJ_DIR%\disk_scanner.o" ^
    "%OBJ_DIR%\history_store.o" ^
    "%OBJ_DIR%\test_core.o" ^
    -lsqlite3 -lz -lsetupapi -lcfgmgr32 -lole32 -loleaut32 -lwbemuuid -lshell32 -luuid ^
    -o "%OBJ_DIR%\test_core.exe"
if errorlevel 1 goto :fail

echo [2/2] Running test_core.exe...
"%OBJ_DIR%\test_core.exe"
set "TEST_RC=%ERRORLEVEL%"
del /q "%OBJ_DIR%\test_core.exe" "%OBJ_DIR%\test_core.o" >nul 2>nul
if not "%TEST_RC%"=="0" goto :fail
if "%NO_PAUSE%"=="0" pause
exit /b 0

:fail
echo [ERROR] Build or test failed. Check MinGW-w64 (UCRT64), windres, and sqlite3 static library.
if "%NO_PAUSE%"=="0" pause
exit /b 1
