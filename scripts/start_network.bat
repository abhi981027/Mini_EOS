@echo off
REM ─── Mini-EOS: Launch all nodes defined in topology.json (Windows) ──────────
REM Assumes mini_eos.exe is in ..\build\Release\ or ..\build\Debug\
REM Usage: start_network.bat [Release|Debug]

set CONFIG=..\topology.json
set BUILD_TYPE=%1
if "%BUILD_TYPE%"=="" set BUILD_TYPE=Release

set EXE=..\build\%BUILD_TYPE%\mini_eos.exe
if not exist "%EXE%" (
    echo [ERROR] Executable not found: %EXE%
    echo Build first:
    echo   cd ..\build ^&^& cmake --build . --config %BUILD_TYPE%
    exit /b 1
)

echo Starting node A ...
start "Node-A" cmd /k "%EXE%" "%CONFIG%" A --debug --ui-port 8081

timeout /t 1 /nobreak >nul

echo Starting node B ...
start "Node-B" cmd /k "%EXE%" "%CONFIG%" B --debug --ui-port 8082

timeout /t 1 /nobreak >nul

echo Starting node C ...
start "Node-C" cmd /k "%EXE%" "%CONFIG%" C --debug --ui-port 8083

timeout /t 1 /nobreak >nul

echo Starting node D ...
start "Node-D" cmd /k "%EXE%" "%CONFIG%" D --debug --ui-port 8084

echo.
echo All nodes started. Close each window to stop a node.
echo Dashboards:
echo   A: http://127.0.0.1:8081/
echo   B: http://127.0.0.1:8082/
echo   C: http://127.0.0.1:8083/
echo   D: http://127.0.0.1:8084/
