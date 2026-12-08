@echo off
setlocal

set "ROOT=%~dp0"
if not defined CSP_SMOOTH_COLOR_ROOT set "CSP_SMOOTH_COLOR_ROOT=%ROOT%third_party\CSP-Smooth-Color"
if not exist "%CSP_SMOOTH_COLOR_ROOT%\CSPMOD\CustomAdjustmentLayerLocator.cpp" (
    echo [ERROR] Set CSP_SMOOTH_COLOR_ROOT to the source directory of ClipStudioPaint-Smooth-Color-Adjustment. See README.md.
    exit /b 1
)

call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1

set OUT=%ROOT%build\bin
set OBJ=%ROOT%build\obj
if not exist "%OUT%" mkdir "%OUT%"
if not exist "%OBJ%" mkdir "%OBJ%"

set CXXFLAGS=/nologo /std:c++17 /O2 /W4 /EHsc /utf-8 /MT /D_CRT_SECURE_NO_WARNINGS /DWIN32_LEAN_AND_MEAN /DNOMINMAX /DUNICODE /D_UNICODE /I"%ROOT%include" /I"%CSP_SMOOTH_COLOR_ROOT%\Common\FilterPlugIn" /I"%CSP_SMOOTH_COLOR_ROOT%\CSPMOD" /I"%CSP_SMOOTH_COLOR_ROOT%\Common\include"

echo [1/5] Compiling core library...
cl %CXXFLAGS% /c /Fo"%OBJ%\\" ^
    "%ROOT%src\core\protocol.cpp" ^
    "%ROOT%src\core\net_utils.cpp" ^
    "%ROOT%src\core\canvas_engine.cpp" ^
    "%ROOT%src\core\shared_layer_undo_guard.cpp" ^
    "%ROOT%src\core\room_server.cpp" ^
    "%ROOT%src\core\multi_room_server.cpp" ^
    "%ROOT%src\core\room_client.cpp" ^
    "%ROOT%src\core\file_sync_bridge.cpp" ^
    "%ROOT%src\hook\csp_hook_engine.cpp" ^
    "%ROOT%src\hook\csp_native_bridge.cpp" ^
    "%ROOT%src\hook\csp_direct_raster_bridge.cpp" ^
    "%ROOT%src\hook\csp_live_render_layer.cpp" ^
    "%ROOT%src\hook\csp_process_bridge.cpp" ^
    "%CSP_SMOOTH_COLOR_ROOT%\CSPMOD\CustomAdjustmentLayerLocator.cpp" ^
    "%CSP_SMOOTH_COLOR_ROOT%\Common\src\json\json_value.cpp" ^
    "%CSP_SMOOTH_COLOR_ROOT%\Common\src\json\json_reader.cpp" ^
    "%CSP_SMOOTH_COLOR_ROOT%\Common\src\json\json_writer.cpp"
if errorlevel 1 exit /b 1

lib /nologo /OUT:"%OBJ%\csp_paletea_core.lib" ^
    "%OBJ%\protocol.obj" ^
    "%OBJ%\net_utils.obj" ^
    "%OBJ%\canvas_engine.obj" ^
    "%OBJ%\shared_layer_undo_guard.obj" ^
    "%OBJ%\room_server.obj" ^
    "%OBJ%\multi_room_server.obj" ^
    "%OBJ%\room_client.obj" ^
    "%OBJ%\file_sync_bridge.obj" ^
    "%OBJ%\csp_hook_engine.obj" ^
    "%OBJ%\csp_native_bridge.obj" ^
    "%OBJ%\csp_direct_raster_bridge.obj" ^
    "%OBJ%\csp_live_render_layer.obj" ^
    "%OBJ%\csp_process_bridge.obj" ^
    "%OBJ%\CustomAdjustmentLayerLocator.obj" ^
    "%OBJ%\json_value.obj" ^
    "%OBJ%\json_reader.obj" ^
    "%OBJ%\json_writer.obj"
if errorlevel 1 exit /b 1

echo [2/5] Building CSPPaleteaPlugin.dll...
cl %CXXFLAGS% /c /Fo"%OBJ%\\" ^
    "%ROOT%src\ui\plugin_ui.cpp" ^
    "%ROOT%src\ui\plugin_ui_cursor.cpp" ^
    "%ROOT%src\ui\plugin_ui_direct_sync.cpp" ^
    "%ROOT%src\ui\plugin_ui_session.cpp" ^
    "%ROOT%src\plugin\csp_plugin_dll.cpp"
if errorlevel 1 exit /b 1

link /nologo /DLL /DEF:"%ROOT%src\plugin\csp_plugin.def" /OUT:"%OUT%\CSPPaleteaPlugin.dll" ^
    "%OBJ%\plugin_ui.obj" ^
    "%OBJ%\plugin_ui_cursor.obj" ^
    "%OBJ%\plugin_ui_direct_sync.obj" ^
    "%OBJ%\plugin_ui_session.obj" ^
    "%OBJ%\csp_plugin_dll.obj" ^
    "%OBJ%\csp_paletea_core.lib" ^
    ws2_32.lib iphlpapi.lib user32.lib gdi32.lib gdiplus.lib comdlg32.lib comctl32.lib shell32.lib ole32.lib
if errorlevel 1 exit /b 1

echo [3/5] Building CSPPaleteaClient.exe...
cl %CXXFLAGS% /Fe"%OUT%\CSPPaleteaClient.exe" /Fo"%OBJ%\\" ^
    "%ROOT%src\host\main_client.cpp" ^
    /link /SUBSYSTEM:WINDOWS user32.lib shell32.lib
if errorlevel 1 exit /b 1

echo [4/5] Building csp-paletea-drawpile-server.exe...
cl %CXXFLAGS% /Fe"%OUT%\csp-paletea-drawpile-server.exe" /Fo"%OBJ%\\" ^
    "%ROOT%src\server\main_server.cpp" ^
    "%OBJ%\protocol.obj" ^
    "%OBJ%\canvas_engine.obj" ^
    "%OBJ%\room_server.obj" ^
    "%OBJ%\multi_room_server.obj" ^
    ws2_32.lib
if errorlevel 1 exit /b 1
copy /Y "%ROOT%start-csp-paletea-drawpile-server.cmd" "%OUT%\" >nul
if errorlevel 1 exit /b 1

echo [5/5] Building csp_paletea_tests.exe...
cl %CXXFLAGS% /Fe"%OUT%\csp_paletea_tests.exe" /Fo"%OBJ%\\" ^
    "%ROOT%tests\test_multi_peer.cpp" ^
    "%OBJ%\csp_paletea_core.lib" ^
    ws2_32.lib iphlpapi.lib user32.lib shell32.lib ole32.lib windowscodecs.lib
if errorlevel 1 exit /b 1

copy /Y "%ROOT%CSPPaleteaAddrTable.json" "%OUT%\CSPPaleteaAddrTable.json" >nul

echo.
echo === BUILD SUCCEEDED ===
echo Outputs in: %OUT%
