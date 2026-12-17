@echo off
setlocal
set "data=%~dp0isolated-data"
if not exist "%data%\." mkdir "%data%"
if not exist "%data%\." exit /b 2
if not exist "%data%\settings.ini" (
    >"%data%\settings.ini" (
        echo [FlowScope]
        echo ElevateOnLaunch=0
        echo AutoCheckUpdates=0
        echo Silent=0
        echo CloseToTray=1
    )
)
if not exist "%data%\settings.ini" exit /b 3
start "" /D "%~dp0dist" "%~dp0dist\FlowScope.exe" --data-dir "%data%" --elevation-attempted
exit /b %errorlevel%
